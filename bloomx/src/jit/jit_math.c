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

#include "../bx_tls.h"
#include "../limit.h"
#include "jit_math.h"
#include "jit_config.h"
#include "../value.h"
#include "../ffi.h"
#include "../error.h"

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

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
/* 72 bytes is pinned in value.h too (bx_value_size_check), where the
   function payload keeps doc and the foreign pointer in one union arm. */
typedef char jit_check_val_size[sizeof(BloomValue) == 72 ? 1 : -1];

#define MAX_FAIL_LABELS 256   /* per distinct (message, line, column) */
/* A1: one landing pad per try/catch statement in a site.  The catch label
   lives inline in the body (bound right after the try block's jump-over);
   the cold error blocks of the try block store the caught message into the
   catch variable's frame slot, restore the shared call depth and jump to
   that label with rsp/rdi/rsi back at their frame-base values. */
#define MAX_TRY_HANDLERS 128
/* Cap on distinct float literals kept on the per-site frame shelf (each slot
   costs 8 frame bytes at the end of the frame, before the alignment pad).
   Beyond it, literals keep the inline movabs+movq path. */
#define JIT_MAX_FCONST 24
typedef struct {
    int catch_label;   /* code label bound at the start of the catch block */
    int slot;          /* frame slot (variable index) of the catch variable */
    int depth_off;     /* frame offset of the saved depth_left, -1 = none  */
} JitTryHandler;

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
    /* Item 9a: cold error blocks whose message is formatted at run time
       (a negative sqrt argument reports its value with %g).  The value is
       in xmm0 when the block is entered; the block calls the formatter and
       stores the returned pointer in err->msg with this node's line/col. */
    int                 dyn_label[MAX_FAIL_LABELS];
    int                 dyn_line[MAX_FAIL_LABELS];
    int                 dyn_col[MAX_FAIL_LABELS];
    int                 dyn_kind[MAX_FAIL_LABELS];  /* A7: 0 sqrt, 1 num.log */
    int                 dyn_count;
    /* Native JIT FFI: cold blocks for an int32 range error.  rax holds the
       offending int64 value when the block is entered; the block formats
       the exact VM message (bx_jit_ffi_int32_range_error) from the declared
       function name and 1-based argument index. */
    int                 ffi_err_label[MAX_FAIL_LABELS];
    const char         *ffi_err_name[MAX_FAIL_LABELS];
    int                 ffi_err_arg[MAX_FAIL_LABELS];
    const char         *ffi_err_pname[MAX_FAIL_LABELS]; /* Gate 4: str-arg name */
    int                 ffi_err_kind[MAX_FAIL_LABELS];  /* 0 int32, 1 str-none, 2 OOM */
    int                 ffi_err_line[MAX_FAIL_LABELS];
    int                 ffi_err_col[MAX_FAIL_LABELS];
    int                 ffi_err_try[MAX_FAIL_LABELS];
    int                 ffi_err_count;
    /* Gate 4: owned NSTR operand scratch slots for str/none comparisons
       (frame offsets, -1 when the site has no str-returning foreign call).
       A borrowed operand is pushed on the machine stack; an owned operand
       waits here so an error while evaluating the other operand can be
       released by the exit sweep. */
    int                 otmp_off;
    /* D5: func frame slot holding this frame's cleanup mark (-1 = this
       body has no owned NSTR slots to register). */
    int                 cleanup_mark_off;
    int                 otmp2_off;
    int                 failed;
    int                 loop_top;   /* loop sites: continue target   (-1 = none)
                                       (item 8a: `cycle N` decrement label) */
    int                 loop_done;  /* loop sites: exit label       (-1 = none) */
    int                 deopt_label;/* loop sites: deopt (return 2) (-1 = none) */
    int                 exit_label; /* loop sites: exit stub (return 3) (-1 = none) */
    /* Item 9b: end label of the inline user-function call currently being
       generated; `<~ expr` (JOP_RET) evaluates the expression and jumps here
       with its value in rax / xmm0.  -1 outside an inlined body. */
    int                 inline_ret_label;
    /* Gate 4: top-level function-body return label.  Equal to
       inline_ret_label at the body's top level; differs inside an inlined
       callee body.  ret_slot is the frame offset holding the owned char*
       (or 0 = none) result of a FUNC returning NSTR/NONE, -1 when unused. */
    int                 func_ret_label;
    int                 ret_slot;
    /* Item 9c (M2): native call frame layout (frame-relative offsets; -1
       when the specialization has no native call sites). */
    int                 calslot;     /* func: saved callee table ptr     */
    int                 capslot;     /* func: saved capture snapshot ptr */
    int                 args_off;    /* outgoing argument array          */
    int                 slots_slot;  /* loop: saved slots pointer        */
    int                 ctx_slot;    /* loop: saved shared ctx pointer   */
    int                 status_off;  /* loop: status out-pointer slot    */
    int                 frame_size;  /* bytes below rbp                  */
    int                 ret_status_label; /* epilogue for status 1 / 3  */
    int                 limit_label;      /* P1 status-4 cold block; -1 none */
    int                 call_err_label[JIT_MAX_CALL_SITES]; /* loop cold  */
    int                 call_err_count;
    /* ── A1: try/catch handler state ──
       try_all holds every try/catch statement's landing pad; cur_try is the
       stack of indices of the try blocks currently being generated and
       try_depth its height.  Each error label / dynamic block / call error
       block remembers the enclosing handler it was created under (-1 =
       uncaught, the historical status-1 return).  depth_off slots live in
       the frame when the site has a shared ctx that calls can consume. */
    JitTryHandler       try_all[MAX_TRY_HANDLERS];
    int                 try_all_count;
    int                 cur_try[JIT_TRY_MAX];
    int                 try_depth;
    int                 try_depth_base;   /* first depth slot offset, -1 none */
    int                 try_slot_next;
    int                 err_try[MAX_FAIL_LABELS];
    int                 dyn_try[MAX_FAIL_LABELS];
    int                 call_err_try[JIT_MAX_CALL_SITES];
    int                 func_call_err_label[JIT_MAX_CALL_SITES];
    int                 func_call_err_try[JIT_MAX_CALL_SITES];
    int                 func_call_err_count;
    /* ── A5: hot-local registers ──
       var_reg[vi] is the callee-saved register (r12-r15) that holds the int
       variable `vi` for the whole site, or -1 when it lives in its frame
       slot.  nregs > 0 means the site saves/restores all four registers in
       its prologue/epilogue (and stores them back to the frame before env
       writeback so the cold error/writeback paths see current values). */
    int                 var_reg[JIT_MAX_PARAMS];
    int                 nregs;
    /* ── Float hot-local registers ──
       freg[vi] is the caller-saved xmm register (xmm3-xmm15) that holds the
       float variable `vi` for the whole site, or -1 when it lives in its
       frame slot.  These are caller-saved under SysV, so every C call site
       spills them to their frame slots before the call and reloads them
       afterwards (emit_spill_fregs / emit_reload_fregs). */
    int                 freg[JIT_MAX_PARAMS];
    int                 nfregs;
    /* ── Float constant shelf ──
       Each distinct float literal used by the site gets an 8-byte frame slot
       (fconst_base + 8*k), written once in the prologue with its raw bits.
       Codegen then reads the literal with a single movsd (or a memory-operand
       addsd/subsd/mulsd) instead of re-materializing movabs+movq at every use.
       Unplanned literals (over the cap or no shelf) keep the old path. */
    int                 fconst_n;
    uint64_t            fconst_bits[JIT_MAX_FCONST];
    int                 fconst_base;   /* frame offset of slot 0, -1 = none */
    /* ── Float store→reload peephole ──
       After a float store into frame slot fst_slot, xmm0 still holds the
       stored value at native buffer position fst_pos.  A float load of the
       same slot may skip its movsd when the buffer is still exactly at
       fst_pos (no instruction emitted since) and no label is bound at that
       position (otherwise another path could jump in with a stale xmm0). */
    int                 fst_slot;      /* -1 = no recorded store */
    size_t              fst_pos;
} MathGen;

/* Plan the float constant shelf for a site after typecheck: collect each
   distinct bit pattern of a JOP_LIT node typed float, up to the cap.  The
   frame slot offsets are assigned once the base offset is known. */
static void plan_fconst(MathGen *g) {
    g->fconst_n = 0;
    g->fconst_base = -1;
    for (int i = 0; i < g->site->op_count; i++) {
        const JitOp *op = &g->site->ops[i];
        if (op->family != JOP_LIT) continue;
        if (jit_tag_type(g->tags[i]) != JIT_TY_FLOAT) continue;
        if ((int)op->a < 0 || op->a >= g->site->const_count) continue;
        uint64_t bits = g->site->consts[op->a];
        int k;
        for (k = 0; k < g->fconst_n; k++)
            if (g->fconst_bits[k] == bits) break;
        if (k < g->fconst_n) continue;
        if (g->fconst_n >= JIT_MAX_FCONST) continue;
        g->fconst_bits[g->fconst_n++] = bits;
    }
}

/* Frame offset of the shelf slot holding this constant's bits, or -1 when
   the literal must be materialized inline. */
static int fconst_off(const MathGen *g, int ci) {
    if (g->fconst_base < 0 || ci < 0 || ci >= g->site->const_count) return -1;
    uint64_t bits = g->site->consts[ci];
    for (int k = 0; k < g->fconst_n; k++)
        if (g->fconst_bits[k] == bits) return g->fconst_base + 8 * k;
    return -1;
}

/* Prologue: store each shelf constant's raw bits into its frame slot once.
   rdi must already be the frame base; rax is scratch. */
static void emit_fconst_init(MathGen *g) {
    for (int k = 0; k < g->fconst_n; k++) {
        jit_emit_mov_imm64(&g->e, JIT_RAX, g->fconst_bits[k]);
        jit_emit_store_r_off(&g->e, JIT_RDI, JIT_RAX, g->fconst_base + 8 * k);
    }
}

/* A1: index in try_all of the innermost active handler, or -1. */
static int cur_try_index(const MathGen *g) {
    return g->try_depth > 0 ? g->cur_try[g->try_depth - 1] : -1;
}

/* A1: restore the frame registers after a jump out of an arbitrary
   expression into a cold landing pad: rdi = frame base, rsp = frame base
   (dropping any half-evaluated operand pushes), and for loop sites the
   saved slots pointer back into rsi.  Scrubs only rdi/rsi/rsp. */
static void emit_landing_setup(MathGen *g) {
    jit_emit_lea_rbp(&g->e, JIT_RDI, -g->frame_size);
    jit_emit_mov_rr(&g->e, JIT_RSP, JIT_RDI);
    if (g->site->kind == JIT_SITE_LOOP && g->slots_slot >= 0)
        jit_emit_load_r_off(&g->e, JIT_RSI, JIT_RDI, g->slots_slot);
}

/* A1: finish a caught error: rax holds the message pointer; store it into
   the catch variable's frame slot, restore the shared call depth saved on
   try entry (so the next call sees the same budget the VM's unwound frames
   would leave) and jump to the catch block. */
static void emit_landing_jump(MathGen *g, const JitTryHandler *h, int msg_in_rax) {
    jit_emit_store_r_off(&g->e, JIT_RDI, JIT_RAX, 8 * h->slot);
    if (h->depth_off >= 0) {
        if (g->site->kind == JIT_SITE_LOOP) {
            jit_emit_load_r_off(&g->e, JIT_RCX, JIT_RDI, g->ctx_slot);
            jit_emit_load_r_off(&g->e, JIT_RAX, JIT_RDI, h->depth_off);
            jit_emit_store_r_off(&g->e, JIT_RCX, JIT_RAX,
                                 (int)offsetof(BxNativeCtx, depth_left));
        } else {
            jit_emit_load_r_off(&g->e, JIT_RAX, JIT_RDI, h->depth_off);
            jit_emit_store_r_off(&g->e, JIT_RBX, JIT_RAX,
                                 (int)offsetof(BxNativeCtx, depth_left));
        }
    }
    jit_emit_jmp_label(&g->e, h->catch_label);
}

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
    /* A1: dedupe only within the same handler context — the same (message,
       line, column) can be reached from differently nested try blocks (e.g.
       one pure callee inlined at two call sites), and each copy's cold
       block must land in its own catch block. */
    int cur_try = cur_try_index(g);
    for (int i = 0; i < g->err_count; i++)
        if (strcmp(g->err_msg[i], msg) == 0 && g->err_line[i] == line &&
            g->err_col[i] == col && g->err_try[i] == cur_try)
            return g->err_label[i];
    if (g->err_count >= MAX_FAIL_LABELS) { g->failed = 1; return 0; }
    int l = jit_label_new(&g->e);
    if (l < 0) { g->failed = 1; return 0; }
    g->err_label[g->err_count] = l;
    g->err_msg[g->err_count]   = msg;
    g->err_line[g->err_count]  = line;
    g->err_col[g->err_count]   = col;
    g->err_try[g->err_count]   = cur_try_index(g);   /* A1 */
    g->err_count++;
    return l;
}

/* ── JIT loop-body batch, item 9a: dynamic error blocks and C calls ────────── */

/* Label for a cold error block that formats its message from the double in
   xmm0 (the VM's sqrt error prints the offending value with "%g"). */
static int dyn_fail_label(MathGen *g, int line, int col, int kind) {
    if (g->dyn_count >= MAX_FAIL_LABELS) { g->failed = 1; return 0; }
    int l = jit_label_new(&g->e);
    if (l < 0) { g->failed = 1; return 0; }
    g->dyn_label[g->dyn_count] = l;
    g->dyn_line[g->dyn_count]  = line;
    g->dyn_col[g->dyn_count]   = col;
    g->dyn_kind[g->dyn_count]  = kind;
    g->dyn_try[g->dyn_count]   = cur_try_index(g);   /* A1 */
    g->dyn_count++;
    return l;
}

/* Native JIT FFI: label for a cold block that reports a foreign call
   failure.  kind 0: int32 argument out of range (value in rax on entry);
   kind 1: none passed to a str argument (pname is the declared parameter
   name); kind 2: OOM copying a string argument; kind 3: stale handle
   argument (the resolve helper stored the exact message); kind 4: OOM
   reserving a handle-table slot for a handle return.  `name` points into
   the FfiFunc retained by the compiled loop/function, so it stays valid as
   long as the code exists. */
static int ffi_fail_label(MathGen *g, int kind, const char *name, int arg_idx,
                          const char *pname, int line, int col) {
    if (g->ffi_err_count >= MAX_FAIL_LABELS) { g->failed = 1; return 0; }
    int l = jit_label_new(&g->e);
    if (l < 0) { g->failed = 1; return 0; }
    g->ffi_err_label[g->ffi_err_count] = l;
    g->ffi_err_name[g->ffi_err_count]  = name;
    g->ffi_err_arg[g->ffi_err_count]   = arg_idx;
    g->ffi_err_pname[g->ffi_err_count] = pname;
    g->ffi_err_kind[g->ffi_err_count]  = kind;
    g->ffi_err_line[g->ffi_err_count]  = line;
    g->ffi_err_col[g->ffi_err_count]   = col;
    g->ffi_err_try[g->ffi_err_count]   = cur_try_index(g);
    g->ffi_err_count++;
    return l;
}

static int ffi_range_label(MathGen *g, const char *name, int arg_idx,
                           int line, int col) {
    return ffi_fail_label(g, 0, name, arg_idx, NULL, line, col);
}

/* The VM's negative-sqrt message, formatted exactly as error_runtime does
   with "%g".  Called from a cold block; the result is copied into the
   runner's error buffer immediately after the native call returns. */
static const char *bx_jit_sqrt_negative_error(double v) {
    static BX_TLS char buf[96];
    snprintf(buf, sizeof(buf),
             "num.sqrt() requires non-negative number, got %g", v);
    return buf;
}

/* A7: the VM's num.log() domain message (x <= 0.0 or NaN). */
static const char *bx_jit_log_range_error(double v) {
    static BX_TLS char buf[96];
    snprintf(buf, sizeof(buf),
             "num.log() requires x > 0, got %g", v);
    return buf;
}

/* A7: formatter used by a dynamic cold block, selected by dyn_kind. */
static void *dyn_formatter(MathGen *g, int i) {
    return (g->dyn_kind[i] == 1)
               ? (void *)(uintptr_t)bx_jit_log_range_error
               : (void *)(uintptr_t)bx_jit_sqrt_negative_error;
}

/* Call a C function from inside the native loop body.  The loop keeps
   rdi (frame values), rsi (env slots) and rbx (err slot) live across
   arbitrary expressions, while the SysV ABI lets a callee clobber rdi/rsi
   and requires rsp to be 16-byte aligned at the call (nested operand
   pushes and the prologue's frame size can leave it at +8).  Save the
   stack pointer in the frame's scratch slot ([rbp - 8]), push rbx-free
   rdi/rsi, align rsp down to 16 bytes, call, then restore rsp and pop the
   two registers.  Only rax, rcx, rdx and xmm registers are caller-clobbered
   afterwards, which is what the expression codegen expects. */
static void emit_spill_fregs(MathGen *g, JitReg base);
static void emit_reload_fregs(MathGen *g, JitReg base);

static void emit_preserved_call(MathGen *g, void *fn) {
    /* Caller-saved float hot locals must survive the C call. */
    emit_spill_fregs(g, JIT_RDI);
    jit_emit_push_r(&g->e, JIT_RDI);
    jit_emit_push_r(&g->e, JIT_RSI);
    jit_emit_store_rbp_disp8(&g->e, JIT_RSP, -8);
    jit_emit_and_rsp_imm8(&g->e, 0xF0);
    jit_emit_call_abs(&g->e, fn);
    jit_emit_load_rbp_disp8(&g->e, JIT_RSP, -8);
    jit_emit_pop_r(&g->e, JIT_RSI);
    jit_emit_pop_r(&g->e, JIT_RDI);
    emit_reload_fregs(g, JIT_RDI);
}

/* Gate 3a handle lift: call bx_jit_ffi_handle_arg(ffi_ptr, arg_idx, token).
   The token is in rax on entry; rdi/rsi (frame base / slots), the float hot
   locals and the current stack layout are preserved, so the caller may keep
   staged arguments on the machine stack or in the outgoing frame area. */
static void emit_preserved_call_handle_arg(MathGen *g, const void *ffi_ptr,
                                           int arg_idx) {
    emit_spill_fregs(g, JIT_RDI);
    jit_emit_push_r(&g->e, JIT_RDI);
    jit_emit_push_r(&g->e, JIT_RSI);
    jit_emit_mov_rr(&g->e, JIT_RCX, JIT_RAX);
    jit_emit_store_rbp_disp8(&g->e, JIT_RSP, -8);
    jit_emit_and_rsp_imm8(&g->e, 0xF0);
    jit_emit_mov_imm64(&g->e, JIT_RDI, (uint64_t)(uintptr_t)ffi_ptr);
    jit_emit_mov_imm64(&g->e, JIT_RSI, (uint64_t)(long long)arg_idx);
    jit_emit_mov_rr(&g->e, JIT_RDX, JIT_RCX);
    jit_emit_call_abs(&g->e, (void *)(uintptr_t)bx_jit_ffi_handle_arg);
    jit_emit_load_rbp_disp8(&g->e, JIT_RSP, -8);
    jit_emit_pop_r(&g->e, JIT_RSI);
    jit_emit_pop_r(&g->e, JIT_RDI);
    emit_reload_fregs(g, JIT_RDI);
}

/* Phase 3: append the scalar payload in rax (raw bits; float payloads are
   already moved out of xmm0) to the list stored in env slot `vi`.  Calls
   bx_jit_list_push(*slots[vi], vtype, payload), preserving rdi/rsi, float
   hot locals and stack contents like the other preserved helpers. */
static void emit_preserved_call_list_push(MathGen *g, int vi, int vtype) {
    emit_spill_fregs(g, JIT_RDI);
    jit_emit_push_r(&g->e, JIT_RDI);
    jit_emit_push_r(&g->e, JIT_RSI);
    jit_emit_store_rbp_disp8(&g->e, JIT_RSP, -8);
    jit_emit_and_rsp_imm8(&g->e, 0xF0);
    jit_emit_mov_rr(&g->e, JIT_RDX, JIT_RAX);            /* payload bits */
    jit_emit_load_r_off(&g->e, JIT_RDI, JIT_RSI, 8 * vi); /* BloomValue* */
    jit_emit_mov_imm64(&g->e, JIT_RSI, (uint64_t)(long long)vtype);
    jit_emit_call_abs(&g->e, (void *)(uintptr_t)bx_jit_list_push);
    jit_emit_load_rbp_disp8(&g->e, JIT_RSP, -8);
    jit_emit_pop_r(&g->e, JIT_RSI);
    jit_emit_pop_r(&g->e, JIT_RDI);
    emit_reload_fregs(g, JIT_RDI);
}

/* Gate 3a handle lift: call fn(ptr) where ptr is in rax on entry; returns rax
   (the registered handle token).  Preserves rdi/rsi, float hot locals and
   stack contents like emit_preserved_call. */
static void emit_preserved_call_ptr_arg(MathGen *g, void *fn) {
    emit_spill_fregs(g, JIT_RDI);
    jit_emit_push_r(&g->e, JIT_RDI);
    jit_emit_push_r(&g->e, JIT_RSI);
    jit_emit_mov_rr(&g->e, JIT_RCX, JIT_RAX);
    jit_emit_store_rbp_disp8(&g->e, JIT_RSP, -8);
    jit_emit_and_rsp_imm8(&g->e, 0xF0);
    jit_emit_mov_rr(&g->e, JIT_RDI, JIT_RCX);
    jit_emit_call_abs(&g->e, fn);
    jit_emit_load_rbp_disp8(&g->e, JIT_RSP, -8);
    jit_emit_pop_r(&g->e, JIT_RSI);
    jit_emit_pop_r(&g->e, JIT_RDI);
    emit_reload_fregs(g, JIT_RDI);
}

/* Gate 3a handle lift: resolve the handle token in rax to its live C pointer
   (token 0 stays 0 = NULL/none).  On an invalid token the resolve helper has
   formatted the exact VM message and control jumps to a cold block. */
static int emit_resolve_handle_in_rax(MathGen *g, const JitCall *call, int a,
                                      int line, int col, const char *name) {
    int skip = jit_label_new(&g->e);
    if (skip < 0) { g->failed = 1; return 0; }
    /* token 0 = none (NULL): leave rax as 0 and skip the lookup */
    jit_emit_test_rr(&g->e, JIT_RAX);
    jit_emit_jcc_label(&g->e, JIT_CC_E, skip);
    /* Resolve on the EXECUTING thread: bx_jit_ffi_handle_arg(ffi_ptr,
       arg_idx, token) reads the active handle table of the thread that runs
       this code (the entered instance's table, swapped in by
       bx_vm_ctx_enter/leave) and formats the exact VM error into the
       thread-local error buffer when the token is invalid.  The old inline
       fast path embedded the compile-time addresses of the TLS handle pair
       as immediates, so a block compiled on one thread and run on another
       (instance handoff) read the wrong thread's table.  Handler 3 on the
       cold path returns that helper's message. */
    int fl = ffi_fail_label(g, 3, name, a + 1,
                            ffi_func_param_name(call->ffi_ptr, a),
                            line, col);
    if (g->failed || g->e.overflow) return 0;
    emit_preserved_call_handle_arg(g, call->ffi_ptr, a + 1);
    if (g->failed || g->e.overflow) return 0;
    jit_emit_test_rr(&g->e, JIT_RAX);
    jit_emit_jcc_label(&g->e, JIT_CC_E, fl);
    jit_label_bind(&g->e, skip);
    return 1;
}

/* Native JIT FFI: format one of the Gate 4 foreign-call errors in a cold
   block and return the message pointer in rax.  For kind 0 (int32 range)
   rdx must already hold the offending value: callers move rax -> rdx first
   so a writeback that uses rax cannot clobber it.  rdi/rsi (frame base /
   loop slots) are preserved across the call so the loop writeback path sees
   them; the caught path re-derives them from rbp anyway. */
static void emit_ffi_message(MathGen *g, int i) {
    emit_spill_fregs(g, JIT_RDI);
    jit_emit_push_r(&g->e, JIT_RDI);
    jit_emit_push_r(&g->e, JIT_RSI);
    if (g->ffi_err_kind[i] == 0) {
        jit_emit_mov_imm64(&g->e, JIT_RDI,
                           (uint64_t)(uintptr_t)g->ffi_err_name[i]);
        jit_emit_mov_imm64(&g->e, JIT_RSI,
                           (uint64_t)(long long)g->ffi_err_arg[i]);
        jit_emit_store_rbp_disp8(&g->e, JIT_RSP, -8);
        jit_emit_and_rsp_imm8(&g->e, 0xF0);
        jit_emit_call_abs(&g->e,
                          (void *)(uintptr_t)bx_jit_ffi_int32_range_error);
    } else if (g->ffi_err_kind[i] == 1) {
        jit_emit_mov_imm64(&g->e, JIT_RDI,
                           (uint64_t)(uintptr_t)g->ffi_err_name[i]);
        jit_emit_mov_imm64(&g->e, JIT_RSI,
                           (uint64_t)(long long)g->ffi_err_arg[i]);
        jit_emit_mov_imm64(&g->e, JIT_RDX,
                           (uint64_t)(uintptr_t)g->ffi_err_pname[i]);
        jit_emit_store_rbp_disp8(&g->e, JIT_RSP, -8);
        jit_emit_and_rsp_imm8(&g->e, 0xF0);
        jit_emit_call_abs(&g->e,
                          (void *)(uintptr_t)bx_jit_ffi_str_none_error);
    } else if (g->ffi_err_kind[i] == 2) {
        jit_emit_mov_imm64(&g->e, JIT_RDI,
                           (uint64_t)(uintptr_t)g->ffi_err_name[i]);
        jit_emit_store_rbp_disp8(&g->e, JIT_RSP, -8);
        jit_emit_and_rsp_imm8(&g->e, 0xF0);
        jit_emit_call_abs(&g->e,
                          (void *)(uintptr_t)bx_jit_ffi_oom_error);
    } else if (g->ffi_err_kind[i] == 3) {
        jit_emit_store_rbp_disp8(&g->e, JIT_RSP, -8);
        jit_emit_and_rsp_imm8(&g->e, 0xF0);
        jit_emit_call_abs(&g->e,
                          (void *)(uintptr_t)bx_jit_ffi_handle_arg_error);
    } else if (g->ffi_err_kind[i] == 5) {
        /* F5: callback error captured by ffi_jit_call (status 3). */
        jit_emit_store_rbp_disp8(&g->e, JIT_RSP, -8);
        jit_emit_and_rsp_imm8(&g->e, 0xF0);
        jit_emit_call_abs(&g->e,
                          (void *)(uintptr_t)bx_jit_ffi_callback_error);
    } else {
        jit_emit_mov_imm64(&g->e, JIT_RDI,
                           (uint64_t)(uintptr_t)g->ffi_err_name[i]);
        jit_emit_store_rbp_disp8(&g->e, JIT_RSP, -8);
        jit_emit_and_rsp_imm8(&g->e, 0xF0);
        jit_emit_call_abs(&g->e,
                          (void *)(uintptr_t)bx_jit_ffi_handle_oom_error);
    }
    jit_emit_load_rbp_disp8(&g->e, JIT_RSP, -8);
    jit_emit_pop_r(&g->e, JIT_RSI);
    jit_emit_pop_r(&g->e, JIT_RDI);
    emit_reload_fregs(g, JIT_RDI);
}

/* Gate 4: small C helpers called from string/none codegen.  Keeping the
   length/truthiness/release sequence in C makes the emitted call one
   alignment-safe C call with no live temporary registers to preserve. */
static long long bx_jit_str_eq(const char *a, const char *b) {
    if (!a || !b) return (a == b) ? 1 : 0;
    return strcmp(a, b) == 0 ? 1 : 0;
}
static long long bx_jit_str_truthy_owned(char *s) {
    long long t = (s && s[0] != '\0') ? 1 : 0;
    bx_str_release(s);
    return t;
}
static long long bx_jit_str_len_owned(char *s) {
    long long n = bx_str_chars(s);
    bx_str_release(s);
    return n;
}
/* P4: str.bytes() on an owned temporary string: read the byte length from
   the header, then release the string. */
static long long bx_jit_str_bytes_owned(char *s) {
    long long n = bx_str_byte_len(s);
    bx_str_release(s);
    return n;
}
/* P3: `a + b` on two non-null strings (NULL/none is checked by the
   generated code before the call).  Same bx_str_concat as the VM's OP_ADD;
   the result is a new owned refcounted string. */
static char *bx_jit_str_concat(const char *a, const char *b) {
    return bx_str_concat(a, b);
}
/* P3 append: `s = s + tail` on a native str local.  Same rule as the VM's
   OP_APPEND: only a uniquely referenced buffer (refs == 1) grows in place,
   with doubling capacity, so n appends copy O(n) bytes instead of O(n^2).
   Returns 1 when the slot was updated in place; 0 when the caller must
   fall back to a fresh concat (shared buffer, growth refused, closed). */
static long long bx_jit_str_append(char **pslot, const char *tail) {
    if (!pslot || !*pslot || !tail) return 0;
    return bx_str_append_inplace(pslot, tail, strlen(tail)) ? 1 : 0;
}

/* P3 S4: str.from(x) for int/float/bool in native loop/function sites.  The
   text comes from value_to_str(), the exact formatter the VM's OP_STR_CONV
   uses; the plain buffer is copied into a refcounted string (owned NSTR) and
   freed at once.  If the refcounted allocation raises a memory-limit abort,
   the plain buffer is freed before the longjmp continues (ErrorGuard, like
   val_str_take). */
static char *bx_jit_owned_from_plain(char *plain) {
    ErrorGuard eg;
    error_guard_push(&eg);
    if (setjmp(eg.jmp) != 0) {
        error_guard_pop(&eg);
        bx_free(plain);
        error_rethrow();
    }
    size_t len = strlen(plain);
    char *s = bx_str_alloc(len);
    memcpy(s, plain, len + 1);
    error_guard_pop(&eg);
    bx_free(plain);
    return s;
}
static char *bx_jit_str_from_int(long long v) {
    return bx_jit_owned_from_plain(value_to_str(val_int(v)));
}
static char *bx_jit_str_from_float_bits(long long bits) {
    double d;
    memcpy(&d, &bits, sizeof(d));
    return bx_jit_owned_from_plain(value_to_str(val_float(d)));
}
static char *bx_jit_str_from_bool(long long b) {
    return bx_jit_owned_from_plain(value_to_str(val_bool(b != 0)));
}

/* D5: register one owned NSTR slot of the calling native frame.  Returns the
   mark (cleanup_count before this frame's first registration); generated
   prologue code saves the first return into the frame's mark slot and the
   epilogue copies it back into ctx->cleanup_count on every normal return.
   The array uses plain host realloc: a failure only forgoes abort cleanup
   (under host OOM), it never touches the script memory budget. */
static long long bx_jit_cleanup_add(BxNativeCtx *ctx, char **slot) {
    long long mark = ctx->cleanup_count;
    if (ctx->cleanup_count >= ctx->cleanup_cap) {
        long long nc = ctx->cleanup_cap ? ctx->cleanup_cap * 2 : 16;
        char ***np = (char ***)realloc(ctx->cleanup, (size_t)nc * sizeof(*np));
        if (!np) return mark;
        ctx->cleanup = np;
        ctx->cleanup_cap = nc;
    }
    ctx->cleanup[ctx->cleanup_count++] = slot;
    return mark;
}

/* Call a C helper with its single argument already in rax (result in rax).
   Preserves rdi/rsi (frame base / loop slots), the float hot locals, and
   any values already pushed on the machine stack. */
static void emit_call_rax_arg(MathGen *g, void *fn) {
    emit_spill_fregs(g, JIT_RDI);
    jit_emit_push_r(&g->e, JIT_RDI);
    jit_emit_push_r(&g->e, JIT_RSI);
    jit_emit_mov_rr(&g->e, JIT_RDI, JIT_RAX);
    jit_emit_store_rbp_disp8(&g->e, JIT_RSP, -8);
    jit_emit_and_rsp_imm8(&g->e, 0xF0);
    jit_emit_call_abs(&g->e, fn);
    jit_emit_load_rbp_disp8(&g->e, JIT_RSP, -8);
    jit_emit_pop_r(&g->e, JIT_RSI);
    jit_emit_pop_r(&g->e, JIT_RDI);
    emit_reload_fregs(g, JIT_RDI);
}

/* Call bx_jit_str_eq with L in rax and R in rcx; result 0/1 in rax. */
static void emit_call_cmp_str(MathGen *g) {
    emit_spill_fregs(g, JIT_RDI);
    jit_emit_push_r(&g->e, JIT_RDI);
    jit_emit_push_r(&g->e, JIT_RSI);
    jit_emit_mov_rr(&g->e, JIT_RDI, JIT_RAX);
    jit_emit_mov_rr(&g->e, JIT_RSI, JIT_RCX);
    jit_emit_store_rbp_disp8(&g->e, JIT_RSP, -8);
    jit_emit_and_rsp_imm8(&g->e, 0xF0);
    jit_emit_call_abs(&g->e, (void *)(uintptr_t)bx_jit_str_eq);
    jit_emit_load_rbp_disp8(&g->e, JIT_RSP, -8);
    jit_emit_pop_r(&g->e, JIT_RSI);
    jit_emit_pop_r(&g->e, JIT_RDI);
    emit_reload_fregs(g, JIT_RDI);
}

/* Call bx_jit_str_concat with L in rax and R in rcx; the owned result
   string comes back in rax.  Preserves rdi/rsi, the float hot locals and
   any values already pushed on the machine stack. */
static void emit_call_str_concat(MathGen *g) {
    emit_spill_fregs(g, JIT_RDI);
    jit_emit_push_r(&g->e, JIT_RDI);
    jit_emit_push_r(&g->e, JIT_RSI);
    jit_emit_mov_rr(&g->e, JIT_RDI, JIT_RAX);
    jit_emit_mov_rr(&g->e, JIT_RSI, JIT_RCX);
    jit_emit_store_rbp_disp8(&g->e, JIT_RSP, -8);
    jit_emit_and_rsp_imm8(&g->e, 0xF0);
    jit_emit_call_abs(&g->e, (void *)(uintptr_t)bx_jit_str_concat);
    jit_emit_load_rbp_disp8(&g->e, JIT_RSP, -8);
    jit_emit_pop_r(&g->e, JIT_RSI);
    jit_emit_pop_r(&g->e, JIT_RDI);
    emit_reload_fregs(g, JIT_RDI);
}

/* Call bx_jit_str_append(&slot, tail) with the slot address in rax and the
   tail in rcx; returns 1 (appended in place) or 0 (fall back to a fresh
   concat) in rax.  Same preservation rules as emit_call_str_concat. */
static void emit_call_str_append(MathGen *g) {
    emit_spill_fregs(g, JIT_RDI);
    jit_emit_push_r(&g->e, JIT_RDI);
    jit_emit_push_r(&g->e, JIT_RSI);
    jit_emit_mov_rr(&g->e, JIT_RDI, JIT_RAX);
    jit_emit_mov_rr(&g->e, JIT_RSI, JIT_RCX);
    jit_emit_store_rbp_disp8(&g->e, JIT_RSP, -8);
    jit_emit_and_rsp_imm8(&g->e, 0xF0);
    jit_emit_call_abs(&g->e, (void *)(uintptr_t)bx_jit_str_append);
    jit_emit_load_rbp_disp8(&g->e, JIT_RSP, -8);
    jit_emit_pop_r(&g->e, JIT_RSI);
    jit_emit_pop_r(&g->e, JIT_RDI);
    emit_reload_fregs(g, JIT_RDI);
}

/* ── Code generation ───────────────────────────────────────────────────────── */

static void gen_expr(MathGen *g, int i, int want_float);
static void gen_int(MathGen *g, int i);
static void gen_float(MathGen *g, int i);
static void gen_bool(MathGen *g, int i);
static int gen_branch_false(MathGen *g, int i, int false_label);
static void gen_err(MathGen *g, int i);
static void gen_truthy(MathGen *g, int i);
static void gen_logic(MathGen *g, int i);
static void gen_call(MathGen *g, int i);
static void gen_nstr(MathGen *g, int i);
static void gen_none(MathGen *g, int i);
static int expr_owned_nstr(const MathGen *g, int i);
static void loop_emit_release_temps(MathGen *g);
static void loop_emit_release_locals(MathGen *g, int param_count);
static void loop_gen_stmt(MathGen *g, int i);
static void loop_gen_loop(MathGen *g, int i);

/* Item 9a: evaluate a numeric builtin argument as a double in xmm0.
   Int arguments are converted with cvtsi2sd, the same instruction the
   VM's (double) cast uses (so large ints round to the nearest double,
   exactly like OP_ABS/FLOOR/CEIL/SQRT/POW/NUM_ROUND do). */
static void gen_arg_double(MathGen *g, int i) {
    if (tag_type_of(g, i) == JIT_MATH_FLOAT) {
        gen_float(g, i);
    } else {
        gen_int(g, i);
        jit_emit_cvtsi2sd(&g->e, JIT_XMM0, JIT_RAX);
    }
}

/* Frame slot (also the parameter index in the generated code) of site
   variable `vi`.  Loop sites (item 3/4): the slot IS the variable index —
   the runner passes one JitMathParam per site variable, so parameters and
   loop-body locals keep their own slots even when a local shadows a
   parameter's name.  Expression sites keep the historical by-name
   parameter lookup their callers rely on. */
static int var_slot(MathGen *g, int vi) {
    /* Item 9c (M1): function sites use the same slot layout (parameters and
       body locals are frame slots 0..var_count-1).  A2: top-level if block
       sites use the loop layout (variable index == frame slot) as well. */
    if (g->site->kind == JIT_SITE_LOOP || g->site->kind == JIT_SITE_FUNC ||
        g->site->kind == JIT_SITE_BLOCK)
        return (vi < g->param_count) ? vi : -1;
    return jit_site_param_index(g->params, g->param_count,
                                jit_site_var_name(g->site, vi));
}

/* ── A5: register allocation for hot int locals ─────────────────────────────
   Loop, block and function sites have a fixed variable-index space and a
   frame slot per variable.  The four callee-saved registers r12-r15 (free
   after rbx/rbp/rdi/rsi keep their loop roles) hold the hottest int-typed
   variables: reads become `mov rax, r12` and assignments `mov r12, rax`
   instead of frame loads/stores.  Everything else (floats, bools, strings,
   lists, captured variables, hidden `cycle N`/`cycle each` locals and the
   catch variable) stays in frame memory, so the numeric subset, error
   behavior and deopt semantics are unchanged; the registers are saved in
   the prologue, restored in every epilogue, and spilled to their frame slots
   before env writeback (register contents survive expressions, error/catch
   paths and native calls because r12-r15 are callee-saved). */
#define JIT_MAX_ALLOC_REGS 4
static const JitReg jit_alloc_regs[JIT_MAX_ALLOC_REGS] = {
    JIT_R12, JIT_R13, JIT_R14, JIT_R15
};
/* Float hot locals use every caller-saved xmm register except the three
   scratch ones (xmm0-xmm2): xmm3-xmm7 first (no REX prefix, shorter code),
   then xmm8-xmm15.  Every C/FFI/JIT call site spills the whole allocated
   set through emit_spill_fregs before the call and reloads it afterwards,
   so the ABI argument registers xmm0-xmm5 used by FFI staging are safe to
   reuse once the spill has run. */
#define JIT_MAX_ALLOC_FREGS 13
static const JitXmm jit_alloc_xmms[JIT_MAX_ALLOC_FREGS] = {
    JIT_XMM3, JIT_XMM4, JIT_XMM5, JIT_XMM6, JIT_XMM7,
    JIT_XMM8, JIT_XMM9, JIT_XMM10, JIT_XMM11, JIT_XMM12, JIT_XMM13,
    JIT_XMM14, JIT_XMM15
};

static void alloc_local_regs(MathGen *g) {
    int n = g->param_count;
    for (int i = 0; i < JIT_MAX_PARAMS; i++) {
        g->var_reg[i] = -1;
        g->freg[i] = -1;
    }
    g->nregs = 0;
    g->nfregs = 0;
    if (n <= 0 || n > JIT_MAX_PARAMS) return;
    if (g->site->kind != JIT_SITE_LOOP && g->site->kind != JIT_SITE_FUNC &&
        g->site->kind != JIT_SITE_BLOCK)
        return;

    int vt[JIT_MAX_PARAMS];
    int uses[JIT_MAX_PARAMS];
    int excl[JIT_MAX_PARAMS];
    for (int i = 0; i < n; i++) { vt[i] = -2; uses[i] = 0; excl[i] = 0; }

    const JitSite *site = g->site;
    /* Function sites use the same allocator for straight-line, recursive and
       loop bodies: the prologue loads a register-allocated parameter straight
       from the incoming args array (no frame copy), so the per-call
       save/restore repays itself even for small bodies such as fib. */
    for (int i = 0; i < site->op_count; i++) {
        const JitOp *op = &site->ops[i];
        int t = jit_tag_type(g->tags[i]);
        switch (op->family) {
            case JOP_VAR: {
                int vi = op->a;
                if (vi < n) {
                    if (vt[vi] == -2) vt[vi] = t;
                    else if (vt[vi] != t) vt[vi] = -3;
                    uses[vi] += 2;
                }
                break;
            }
            case JOP_ASSIGN:
            case JOP_LETX: {
                int vi = op->a;
                if (vi < n) {
                    if (vt[vi] == -2) vt[vi] = t;
                    else if (vt[vi] != t) vt[vi] = -3;
                    uses[vi] += 1;
                }
                break;
            }
            case JOP_TIMES:
                if (op->a < n) excl[op->a] = 1;
                break;
            case JOP_TRY:
                if (op->b < n) excl[op->b] = 1;
                break;
            case JOP_LISTPUSH:
                if (op->a < n) excl[op->a] = 1;
                break;
            case JOP_EACH: {
                if (op->a < n) excl[op->a] = 1;
                int koff = op->b;
                for (int k = 1; k <= 3; k++) {
                    if (koff >= 0 && koff + k < site->kid_count) {
                        int vi = site->kids[koff + k];
                        if (vi >= 0 && vi < n) excl[vi] = 1;
                    }
                }
                break;
            }
            default:
                break;
        }
    }

    int picked[JIT_MAX_ALLOC_REGS];
    int np = 0;
    for (;;) {
        int best = -1, best_use = 0;
        for (int vi = 0; vi < n; vi++) {
            if (vt[vi] != JIT_MATH_INT || excl[vi] || uses[vi] <= 0) continue;
            if (jit_site_var_is_captured(site, vi)) continue;
            int already = 0;
            for (int k = 0; k < np; k++) if (picked[k] == vi) already = 1;
            if (already) continue;
            if (uses[vi] > best_use) { best = vi; best_use = uses[vi]; }
        }
        if (best < 0 || np >= JIT_MAX_ALLOC_REGS) break;
        picked[np++] = best;
    }
    for (int k = 0; k < np; k++)
        g->var_reg[picked[k]] = (int)jit_alloc_regs[k];
    g->nregs = np;

    /* Float locals: same viability rules as the int allocation (fixed type,
       not excluded, not captured).  The XMM registers are caller-saved, so
       sites with C calls spill/reload them around each call. */
    int fpicked[JIT_MAX_ALLOC_FREGS];
    int nf = 0;
    /* A site that makes native FFI calls typically calls C several times per
       loop iteration (the foreign call plus libm helpers); spilling and
       reloading the float pool around each call outweighs the register
       savings there, so those sites keep float locals in frame memory. */
    int has_ffi = 0;
    for (int i = 0; i < site->op_count; i++) {
        const JitOp *op = &site->ops[i];
        if (op->family == JOP_CALL && op->a < (uint16_t)site->call_count &&
            site->calls[op->a].state == JIT_CALL_FOREIGN) {
            has_ffi = 1;
            break;
        }
    }
    if (!has_ffi) {
        for (;;) {
            int best = -1, best_use = 0;
            for (int vi = 0; vi < n; vi++) {
                if (vt[vi] != JIT_MATH_FLOAT || excl[vi] || uses[vi] <= 0) continue;
                if (jit_site_var_is_captured(site, vi)) continue;
                int already = 0;
                for (int k = 0; k < nf; k++) if (fpicked[k] == vi) already = 1;
                if (already) continue;
                if (uses[vi] > best_use) { best = vi; best_use = uses[vi]; }
            }
            if (best < 0 || nf >= JIT_MAX_ALLOC_FREGS) break;
            fpicked[nf++] = best;
        }
        for (int k = 0; k < nf; k++)
            g->freg[fpicked[k]] = (int)jit_alloc_xmms[k];
    }
    g->nfregs = nf;
}

/* Float hot-local register helpers. */
static int fvar_reg(const MathGen *g, int vi) {
    return (vi >= 0 && vi < JIT_MAX_PARAMS) ? g->freg[vi] : -1;
}

/* Spill every allocated float register to its frame slot.  `base` is the
   frame value array (rdi at every spill point). */
static void emit_spill_fregs(MathGen *g, JitReg base) {
    for (int i = 0; i < g->param_count && i < JIT_MAX_PARAMS; i++)
        if (g->freg[i] >= 0)
            jit_emit_movsd_store_off(&g->e, base, (JitXmm)g->freg[i], 8 * i);
}

/* Reload every allocated float register from its frame slot.  Only
   the allocated pool registers (xmm3-xmm15) and memory reads are touched,
   so xmm0 (return value) and every general register (status, result bits)
   survive untouched. */
static void emit_reload_fregs(MathGen *g, JitReg base) {
    for (int i = 0; i < g->param_count && i < JIT_MAX_PARAMS; i++)
        if (g->freg[i] >= 0)
            jit_emit_movsd_load_off(&g->e, (JitXmm)g->freg[i], base, 8 * i);
}

/* Load variable `vi` (frame slot `pi`) into rax. */
static void emit_load_var(MathGen *g, int vi, int pi) {
    int r = (vi >= 0 && vi < JIT_MAX_PARAMS) ? g->var_reg[vi] : -1;
    if (r >= 0) jit_emit_mov_rr(&g->e, JIT_RAX, (JitReg)r);
    else        jit_emit_load_r_off(&g->e, JIT_RAX, JIT_RDI, 8 * pi);
}

/* Store rax into variable `vi` (frame slot `pi`). */
static void emit_store_var(MathGen *g, int vi, int pi) {
    int r = (vi >= 0 && vi < JIT_MAX_PARAMS) ? g->var_reg[vi] : -1;
    if (r >= 0) jit_emit_mov_rr(&g->e, (JitReg)r, JIT_RAX);
    else        jit_emit_store_r_off(&g->e, JIT_RDI, JIT_RAX, 8 * pi);
}

/* Store the float result in xmm0 into variable `vi` (frame slot `pi`):
   straight into its allocated xmm register when it has one, otherwise via
   rax into the frame slot (the historical path). */
static void emit_store_var_float(MathGen *g, int vi, int pi) {
    int xr = fvar_reg(g, vi);
    if (xr >= 0) {
        jit_emit_movsd_xmm_xmm(&g->e, (JitXmm)xr, JIT_XMM0);
        return;
    }
    jit_emit_movq_gpr_xmm(&g->e, JIT_RAX, JIT_XMM0);
    jit_emit_store_r_off(&g->e, JIT_RDI, JIT_RAX, 8 * pi);
    g->fst_slot = pi;
    g->fst_pos = jitbuf_len(g->e.buf);
}

/* True when xmm0 already holds frame float slot `pi`: the last emitted
   instruction was the store of that same value to `pi`, nothing has been
   emitted since, and no label is bound at the current position. */
static int fst_live(const MathGen *g, int pi) {
    if (g->fst_slot != pi || g->fst_pos != jitbuf_len(g->e.buf)) return 0;
    const JitEmitter *e = &g->e;
    for (int l = 0; l < e->label_count; l++)
        if (e->label_pos[l] == g->fst_pos) return 0;
    return 1;
}

/* A pure float leaf: a float-typed variable or float literal.  Evaluating
   it has no side effects and cannot raise a BloomX error, so binary float
   arithmetic may evaluate the other operand first and combine with the leaf
   directly, without spilling the left operand to the machine stack. */
static int float_leaf_ok(MathGen *g, int i) {
    if (i < 0 || i >= g->site->op_count) return 0;
    const JitOp *op = &g->site->ops[i];
    if (tag_type_of(g, i) != JIT_MATH_FLOAT) return 0;
    if (op->family == JOP_LIT) return 1;
    if (op->family == JOP_VAR) return var_slot(g, op->a) >= 0;
    return 0;
}

/* Load a leaf accepted by float_leaf_ok into xmm.  rax is scratch for
   literals. */
static void emit_load_float_leaf(MathGen *g, int i, JitXmm xmm) {
    const JitOp *op = &g->site->ops[i];
    if (op->family == JOP_LIT) {
        int off = fconst_off(g, op->a);
        if (off >= 0) {
            jit_emit_movsd_load_off(&g->e, xmm, JIT_RDI, off);
            return;
        }
        uint64_t bits = g->site->consts[op->a];
        jit_emit_mov_imm64(&g->e, JIT_RAX, bits);
        jit_emit_movq_xmm_gpr(&g->e, xmm, JIT_RAX);
        return;
    }
    int pi = var_slot(g, op->a);
    int xr = fvar_reg(g, op->a);
    if (xr >= 0) jit_emit_movsd_xmm_xmm(&g->e, xmm, (JitXmm)xr);
    else         jit_emit_movsd_load_off(&g->e, xmm, JIT_RDI, 8 * pi);
}

/* Direct operand form of a float leaf: a hot-local pool register (xmm3-
   xmm15) or a memory location [rdi+off] (shelf literal or frame-slot
   variable).  Only an off-shelf literal has no direct form and still has
   to be materialized into a register. */
typedef struct {
    int kind;   /* 0 = none, 1 = xmm register, 2 = [rdi + off] */
    int reg;    /* JitXmm when kind == 1 */
    int off;    /* frame offset when kind == 2 */
} FloatLeafOp;

static FloatLeafOp float_leaf_op(MathGen *g, int i) {
    FloatLeafOp o = {0, -1, 0};
    const JitOp *op = &g->site->ops[i];
    if (op->family == JOP_LIT) {
        int off = fconst_off(g, op->a);
        if (off >= 0) { o.kind = 2; o.off = off; }
        return o;
    }
    int xr = fvar_reg(g, op->a);
    if (xr >= 0) { o.kind = 1; o.reg = xr; return o; }
    int pi = var_slot(g, op->a);
    if (pi >= 0) { o.kind = 2; o.off = 8 * pi; }
    return o;
}

/* Load leaf `i` (operand form `o`) into xmm.  kind 0 falls back to the
   materializing path (scratch rax). */
static void emit_load_float_leafop(MathGen *g, int i, FloatLeafOp o, JitXmm xmm) {
    if (o.kind == 1) { jit_emit_movsd_xmm_xmm(&g->e, xmm, (JitXmm)o.reg); return; }
    if (o.kind == 2) { jit_emit_movsd_load_off(&g->e, xmm, JIT_RDI, o.off); return; }
    emit_load_float_leaf(g, i, xmm);
}

/* dst op= xmm (scalar double).  DIV is never routed here. */
static void emit_sd_op_reg(MathGen *g, uint8_t subop, JitXmm dst, JitXmm src) {
    if (subop == JAR_ADD)      jit_emit_addsd(&g->e, dst, src);
    else if (subop == JAR_SUB) jit_emit_subsd(&g->e, dst, src);
    else                       jit_emit_mulsd(&g->e, dst, src);
}

/* dst op= leaf operand `o` directly: register-register or register-memory
   (addsd/subsd/mulsd xmm, xmm|[rdi+off]), skipping the scratch-bowl copy.
   Callers guarantee o.kind != 0 and subop != DIV. */
static void emit_sd_leafop(MathGen *g, uint8_t subop, JitXmm dst, FloatLeafOp o) {
    if (o.kind == 1) { emit_sd_op_reg(g, subop, dst, (JitXmm)o.reg); return; }
    if (subop == JAR_ADD)      jit_emit_addsd_mem(&g->e, dst, JIT_RDI, o.off);
    else if (subop == JAR_SUB) jit_emit_subsd_mem(&g->e, dst, JIT_RDI, o.off);
    else                       jit_emit_mulsd_mem(&g->e, dst, JIT_RDI, o.off);
}

/* Direct operand form of a pure int leaf: an int variable in its
   callee-saved hot-local register (kind 1), an int variable in its frame
   slot (kind 2, [rdi+off]), or an int literal that fits a signed imm32
   (kind 3).  Complex expressions and wider literals have no direct form
   (kind 0) and keep the general evaluation path. */
typedef struct {
    int kind;   /* 0 none, 1 reg, 2 [rdi+off], 3 imm32 */
    int reg;
    int off;
    int imm;
} IntLeafOp;

static IntLeafOp int_leaf_op(MathGen *g, int i) {
    IntLeafOp o = {0, -1, 0, 0};
    if (i < 0 || i >= g->site->op_count) return o;
    if (tag_type_of(g, i) != JIT_MATH_INT) return o;
    const JitOp *op = &g->site->ops[i];
    if (op->family == JOP_LIT) {
        if (op->a >= (uint16_t)g->site->const_count) return o;
        int64_t v = (int64_t)g->site->consts[op->a];
        if (v < -2147483648LL || v > 2147483647LL) return o;
        o.kind = 3;
        o.imm = (int)v;
        return o;
    }
    if (op->family == JOP_VAR) {
        int vi = op->a;
        if (vi >= g->site->var_count) return o;
        int pi = var_slot(g, vi);
        if (pi < 0) return o;
        int r = (vi >= 0 && vi < JIT_MAX_PARAMS) ? g->var_reg[vi] : -1;
        if (r >= 0) { o.kind = 1; o.reg = r; return o; }
        o.kind = 2;
        o.off = 8 * pi;
        return o;
    }
    return o;
}

/* Float store peephole for `target = rhs` where `target` has an allocated
   xmm register.  When rhs is `target + expr` or `target * expr` (the same
   float variable as the left operand of a commutative op), evaluate expr
   into xmm0 and accumulate straight into the target's register, skipping
   the extra copy through xmm0.  `target = target * C + K` with both C and
   K pure leaves in direct operand form is fused into one multiply and one
   add on the target's register value (two IEEE roundings, no FMA, so the
   result is bit-identical to the unfused sequence).  Returns 1 when it
   emitted the store, 0 when the caller should evaluate rhs normally and
   call emit_store_var_float. */
static int try_store_acc_float(MathGen *g, int target_vi, int rhs) {
    int xr = fvar_reg(g, target_vi);
    if (xr < 0) return 0;
    if (rhs < 0 || rhs >= g->site->op_count) return 0;
    const JitOp *rop = &g->site->ops[rhs];
    if (rop->family != JOP_ARITH) return 0;
    if (rop->subop != JAR_ADD && rop->subop != JAR_MUL) return 0;
    if (tag_type_of(g, rhs) != JIT_MATH_FLOAT) return 0;
    const JitOp *lop = &g->site->ops[rop->a];
    if (rop->subop == JAR_ADD && lop->family == JOP_ARITH &&
        lop->subop == JAR_MUL &&
        tag_type_of(g, rop->a) == JIT_MATH_FLOAT &&
        (int)lop->a < g->site->op_count && (int)lop->b < g->site->op_count) {
        const JitOp *mlop = &g->site->ops[lop->a];
        int C = lop->b, K = rop->b;
        if (mlop->family == JOP_VAR && (int)mlop->a == target_vi &&
            tag_type_of(g, lop->a) == JIT_MATH_FLOAT &&
            float_leaf_ok(g, C) && float_leaf_ok(g, K)) {
            FloatLeafOp co = float_leaf_op(g, C);
            FloatLeafOp ko = float_leaf_op(g, K);
            if (co.kind != 0 && ko.kind != 0) {
                /* xmm0 = round(x * C), then round(xmm0 + K); x's register
                   is untouched until the final store, so C and K may read
                   the old x.  Both leaves are pure (cannot raise). */
                jit_emit_movsd_xmm_xmm(&g->e, JIT_XMM0, (JitXmm)xr);
                emit_sd_leafop(g, JAR_MUL, JIT_XMM0, co);
                emit_sd_leafop(g, JAR_ADD, JIT_XMM0, ko);
                jit_emit_movsd_xmm_xmm(&g->e, (JitXmm)xr, JIT_XMM0);
                return 1;
            }
        }
    }
    if (lop->family != JOP_VAR || (int)lop->a != target_vi) return 0;
    if (tag_type_of(g, rop->a) != JIT_MATH_FLOAT) return 0;
    gen_expr(g, rop->b, 1);
    if (g->failed || g->e.overflow) return 1;
    if (rop->subop == JAR_ADD)
        jit_emit_addsd(&g->e, (JitXmm)xr, JIT_XMM0);
    else
        jit_emit_mulsd(&g->e, (JitXmm)xr, JIT_XMM0);
    return 1;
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
   Item 9c (M4): function sites index a list parameter whose frame slot holds
   the borrowed BloomValue* (rdi is the frame base); the runner already
   validated the list's uniform element type before native code ran and no
   native code mutates a list, so there is no element-type guard and no
   deopt path.
   Scratch: rax, rcx, rdx. */
static void gen_index_load(MathGen *g, int i, int is_float) {
    const JitOp *op = &g->site->ops[i];
    /* Item 4: only a real list parameter is indexable; a loop-body local
       that shadows its name is not (the type pass declines such loops). */
    int pi = op->a;
    int is_func = g->site->kind == JIT_SITE_FUNC;
    if ((g->site->kind != JIT_SITE_LOOP && !is_func) ||
        pi < 0 || pi >= g->param_count ||
        jit_site_var_is_local(g->site, pi) ||
        g->params[pi].list_elem == 0 ||
        (!is_func && g->deopt_label < 0)) {
        g->failed = 1;
        return;
    }

    gen_int(g, op->b);                            /* rax = index */
    if (g->failed || g->e.overflow) return;

    int nonneg = jit_label_new(&g->e);
    if (nonneg < 0) { g->failed = 1; return; }
    if (is_func)
        jit_emit_load_r_off(&g->e, JIT_RCX, JIT_RDI, 8 * pi); /* list ptr  */
    else
        jit_emit_load_r_off(&g->e, JIT_RCX, JIT_RSI, 8 * pi); /* slot ptr  */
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
    jit_emit_imul_imm32(&g->e, JIT_RAX, JIT_RAX, (int)sizeof(BloomValue));
    jit_emit_add_rr(&g->e, JIT_RAX, JIT_RCX);     /* rax = &items[i] */

    if (!is_func) {
        jit_emit_load_r32_off(&g->e, JIT_RDX, JIT_RAX, 0);  /* element type */
        jit_emit_cmp_imm8(&g->e, JIT_RDX, is_float ? VAL_FLOAT : VAL_INT);
        jit_emit_jcc_label(&g->e, JIT_CC_NE, g->deopt_label);
    }

    if (is_float)
        jit_emit_movsd_load_off(&g->e, JIT_XMM0, JIT_RAX, 8);
    else
        jit_emit_load_r_off(&g->e, JIT_RAX, JIT_RAX, 8);
}

/* list.at(list_var, idx) in a loop or top-level if block: the same element
   load as gen_index_load (negative index + len, unsigned bounds check,
   element type guard), with two differences that make it list.at:
   - the list is the site variable op->a (a list variable/parameter, never a
     loop-body local), the index is the expression op->b;
   - an out-of-range index is NOT an error in list.at (it returns none), so
     both the bounds check and the element type guard jump to the deopt label
     instead: the native loop returns 2 with nothing written back and the VM
     runs the loop from the top, producing none / the exact VM result.
   Only reachable for the specializations the type pass accepted (uniform
   int or float element list, int index).  Scratch: rax, rcx, rdx. */
static void gen_list_at(MathGen *g, int i, int is_float) {
    const JitOp *op = &g->site->ops[i];
    const JitOp *aop = &g->site->ops[op->a];   /* the list operand (VAR) */
    int pi = aop->a;                           /* its site variable      */
    if ((g->site->kind != JIT_SITE_LOOP && g->site->kind != JIT_SITE_BLOCK) ||
        g->deopt_label < 0 || aop->family != JOP_VAR ||
        pi < 0 || pi >= g->param_count || !g->params ||
        jit_site_var_is_local(g->site, pi) ||
        g->params[pi].list_elem != (is_float ? 2 : 1)) {
        g->failed = 1;
        return;
    }

    gen_int(g, op->b);                                    /* rax = index */
    if (g->failed || g->e.overflow) return;

    int nonneg = jit_label_new(&g->e);
    if (nonneg < 0) { g->failed = 1; return; }
    jit_emit_load_r_off(&g->e, JIT_RCX, JIT_RSI, 8 * pi); /* slot ptr    */
    jit_emit_load_r32_off(&g->e, JIT_RDX, JIT_RCX, 16);   /* len (u32)   */
    jit_emit_test_rr(&g->e, JIT_RAX);
    jit_emit_jcc_label(&g->e, JIT_CC_GE, nonneg);
    jit_emit_add_rr(&g->e, JIT_RAX, JIT_RDX);             /* i < 0: i += len */
    jit_label_bind(&g->e, nonneg);

    jit_emit_cmp_rr(&g->e, JIT_RAX, JIT_RDX);
    jit_emit_jcc_label(&g->e, JIT_CC_AE, g->deopt_label); /* OOB -> VM none */

    jit_emit_load_r_off(&g->e, JIT_RCX, JIT_RCX, 8);      /* items ptr    */
    jit_emit_imul_imm32(&g->e, JIT_RAX, JIT_RAX, (int)sizeof(BloomValue));
    jit_emit_add_rr(&g->e, JIT_RAX, JIT_RCX);             /* &items[i]    */

    jit_emit_load_r32_off(&g->e, JIT_RDX, JIT_RAX, 0);    /* element type */
    jit_emit_cmp_imm8(&g->e, JIT_RDX, is_float ? VAL_FLOAT : VAL_INT);
    jit_emit_jcc_label(&g->e, JIT_CC_NE, g->deopt_label);

    if (is_float)
        jit_emit_movsd_load_off(&g->e, JIT_XMM0, JIT_RAX, 8);
    else
        jit_emit_load_r_off(&g->e, JIT_RAX, JIT_RAX, 8);
}

/* ── JIT loop-body batch, item 9b: inlined pure user-function call ──────────
   A JOP_CALL op has already been expanded (jit_site_inline_calls): the
   callee's parameters are native locals with frame slots, and its body ops
   live in the site's appended range with `body_root` as the body block.
   Codegen:
     1. evaluate the arguments left to right (source order, so an argument
        error fires first) and store each result into its parameter local's
        frame slot (int/bool payload from rax, float bits from xmm0);
     2. emit the inline body as ordinary statements with `inline_ret_label`
        set to a fresh end label: `<~ expr` (JOP_RET) evaluates the expression
        and jumps to the end label, and the callee body always ends with a
        top-level return, so control leaves the body only through the label;
     3. bind the end label — the returned value is in rax (int/bool) or xmm0
        (float), exactly where the enclosing gen_* expects it.
   An error inside the body jumps to its own cold block, which writes the
   loop variables back first (callee locals are JIT_VAR_LOCAL and skipped)
   and reports the callee's source line/column from the cloned AST. */
/* ── Item 9c (M2, 9c follow-up fast ABI): native call ──────────────────────
   Calls the callee's compiled entry directly:
     - arguments are evaluated left to right and pushed (a nested native call
       inside a later argument reuses the same outgoing-argument area, so the
       values are moved into the area only after every argument has been
       evaluated).  Argument errors therefore fire before the call-site
       overflow check, matching the VM where arguments are pushed before
       OP_CALL checks the stack;
     - the fast ABI (jit_math.h): rdi = the ONE shared ctx of the whole
       native call tree, rsi = outgoing argument array, rdx = callee's own
       edge table, rcx = capture snapshot.  Entry and table come from this
       body's callee table at edge k (function bodies: the table saved at
       entry in frame slot calslot; loops: ctx->callees through the saved
       ctx pointer);
     - depth: one in-place counter in the shared ctx (ctx->depth_left).
       `dec [ctx+depth_left]; js overflow` refuses when the old value was
       <= 0; a successful call returns with `inc` so siblings see the same
       budget.  Errors and exit unwind to the root and never restore it.
       At exhaustion the call jumps to the "call stack overflow" cold block
       with the call's own line/column — the same error the VM raises at
       that OP_CALL;
     - after the call status is in rax and the result bits in rdx (SysV
       returns the two-eightbyte BxNativeResult in rax:rdx):
         0 -> inc depth, result to rax / xmm0 (this call's type);
         1 -> function bodies return 1 as-is (ctx->err already holds the
              callee's message/line/column: the ctx is shared); a loop
              writes its frame slots back and copies ctx->err to its own
              err out-parameter;
         3 -> ctx->exit_code is already set (shared ctx): a function body
              returns 3, a loop stores the code through its status
              out-parameter, exactly like the loop's own exit stub.
       The callee may clobber rdi/rsi, so the frame base (and the loop's
       slot-pointer register) is reloaded from rbp. */
/* True when the expression subtree at op `root` contains a call (JOP_CALL
   covers native, foreign and inlined calls).  Evaluating such an argument
   can reuse this body's outgoing-argument area, so the caller must stage
   arguments on the machine stack instead of storing them directly into the
   frame area.  Unknown op families are treated as unsafe. */
static int arg_subtree_has_call(const JitSite *site, int root, int depth) {
    if (root < 0 || root >= site->op_count || depth > 64) return 1;
    const JitOp *op = &site->ops[root];
    switch (op->family) {
        case JOP_LIT:
        case JOP_VAR:
            return 0;
        case JOP_UNARY:
        case JOP_CONV:
        case JOP_BUILTIN:
            return arg_subtree_has_call(site, op->a, depth + 1);
        case JOP_INDEX:
            return arg_subtree_has_call(site, op->b, depth + 1);
        case JOP_ARITH:
        case JOP_CMP:
        case JOP_LOGIC:
            return arg_subtree_has_call(site, op->a, depth + 1) ||
                   arg_subtree_has_call(site, op->b, depth + 1);
        default:
            return 1;
    }
}

static void gen_native_call(MathGen *g, int i) {
    if (g->failed || g->e.overflow) return;
    const JitOp *op = &g->site->ops[i];
    if (g->args_off < 0 || op->a >= (uint16_t)g->site->call_count) {
        g->failed = 1;
        return;
    }
    const JitCall *call = &g->site->calls[op->a];
    int k  = (int)op->a;
    int rt = tag_type_of(g, i);
    int is_loop = g->site->kind == JIT_SITE_LOOP;
    if (rt != JIT_MATH_INT && rt != JIT_MATH_FLOAT && rt != JIT_MATH_BOOL) {
        g->failed = 1;
        return;
    }
    /* No argument subtree contains a call: each evaluated argument can be
       stored straight into its outgoing slot (left to right, error order
       unchanged) instead of a push/pop round trip. */
    int direct_args = 1;
    for (int a = 0; a < call->argc; a++) {
        int root = g->site->kids[call->args_off + a];
        if (arg_subtree_has_call(g->site, root, 0)) { direct_args = 0; break; }
    }
    for (int a = 0; a < call->argc; a++) {
        int root = g->site->kids[call->args_off + a];
        int at = tag_type_of(g, root);
        uint8_t tv = tag_variant_of(g, root);
        if (at < 0 && tv == JTV_LIST_I) at = JIT_TY_LISTI;
        else if (at < 0 && tv == JTV_LIST_F) at = JIT_TY_LISTF;
        if (at == JIT_TY_LISTI || at == JIT_TY_LISTF) {
            /* Item 9c (M4): a list parameter is passed by pointer to its
               borrowed BloomValue (its frame slot).  Only function-body
               sites pass lists (the type pass declines lists in loops). */
            if (is_loop) { g->failed = 1; return; }
            const JitOp *aop = &g->site->ops[root];
            int vi = (aop->family == JOP_VAR) ? (int)aop->a : -1;
            if (vi < 0 || vi >= g->param_count ||
                jit_site_var_is_local(g->site, vi) ||
                g->params[vi].list_elem == 0) { g->failed = 1; return; }
            jit_emit_load_r_off(&g->e, JIT_RAX, JIT_RDI, 8 * vi);
        } else {
            if (at != JIT_MATH_INT && at != JIT_MATH_FLOAT &&
                at != JIT_MATH_BOOL) { g->failed = 1; return; }
            gen_expr(g, root, 0);
            if (g->failed || g->e.overflow) return;
            if (at == JIT_MATH_FLOAT)
                jit_emit_movq_gpr_xmm(&g->e, JIT_RAX, JIT_XMM0);
        }
        if (direct_args)
            jit_emit_store_r_off(&g->e, JIT_RDI, JIT_RAX, g->args_off + 8 * a);
        else
            jit_emit_push_r(&g->e, JIT_RAX);
    }
    if (!direct_args) {
        for (int a = call->argc - 1; a >= 0; a--) {
            jit_emit_pop_r(&g->e, JIT_RAX);
            jit_emit_store_r_off(&g->e, JIT_RDI, JIT_RAX, g->args_off + 8 * a);
        }
    }
    /* Float hot locals are caller-saved: spill before the callee can
       clobber the allocated xmm registers (rdi is still the frame base
       here). */
    emit_spill_fregs(g, JIT_RDI);
    /* rsi = outgoing argument array (frame base + args_off). */
    jit_emit_lea_rbp(&g->e, JIT_RSI, g->args_off - g->frame_size);
    if (is_loop) {
        /* rdi still holds the frame base: load the shared ctx from its
           frame slot, then the loop's edge table and captures from ctx. */
        jit_emit_load_r_off(&g->e, JIT_RDI, JIT_RDI, g->ctx_slot);
        jit_emit_load_r_off(&g->e, JIT_RAX, JIT_RDI,
                            (int)offsetof(BxNativeCtx, callees));
        jit_emit_load_r_off(&g->e, JIT_RAX, JIT_RAX,
                            (int)offsetof(BxFuncCallTable, edges));
        jit_emit_load_r_off(&g->e, JIT_RDX, JIT_RAX,
                            k * (int)sizeof(BxFuncCallEdge) +
                            (int)offsetof(BxFuncCallEdge, callees));
        jit_emit_load_r_off(&g->e, JIT_RAX, JIT_RAX,
                            k * (int)sizeof(BxFuncCallEdge) +
                            (int)offsetof(BxFuncCallEdge, fn));
    } else {
        /* rdi is the frame base: calslot holds the edge array pointer saved
           by the prologue, so one load gives both the callee entry and its
           callee table.  The callee reads the capture snapshot from the
           shared ctx (ctx->captures), so rcx needs no pass-through. */
        jit_emit_load_r_off(&g->e, JIT_RAX, JIT_RDI, g->calslot);
        jit_emit_load_r_off(&g->e, JIT_RDX, JIT_RAX,
                            k * (int)sizeof(BxFuncCallEdge) +
                            (int)offsetof(BxFuncCallEdge, callees));
        jit_emit_load_r_off(&g->e, JIT_RAX, JIT_RAX,
                            k * (int)sizeof(BxFuncCallEdge) +
                            (int)offsetof(BxFuncCallEdge, fn));
        jit_emit_mov_rr(&g->e, JIT_RDI, JIT_RBX);         /* rdi = ctx */
    }
    int ovf = fail_label(g, "call stack overflow", op->line, op->col);
    if (g->failed) return;
    jit_emit_dec_mem(&g->e, JIT_RDI, (int)offsetof(BxNativeCtx, depth_left));
    jit_emit_jcc_label(&g->e, JIT_CC_S, ovf);             /* old <= 0 */
    jit_emit_call_r(&g->e, JIT_RAX);
    jit_emit_lea_rbp(&g->e, JIT_RDI, -g->frame_size);     /* frame base */
    emit_reload_fregs(g, JIT_RDI);                        /* restore float hot locals */
    if (is_loop)
        jit_emit_load_r_off(&g->e, JIT_RSI, JIT_RDI, g->slots_slot);
    jit_emit_test_rr(&g->e, JIT_RAX);
    if (!is_loop) {
        /* function bodies: any non-zero status (1 error, 3 exit) unwinds
           as-is; ctx->err / ctx->exit_code are already in the shared ctx.
           A1: inside a try block a status 1 (callee error) jumps to a cold
           block that lands in the catch block instead; status 3 (exit) is
           never catchable and still unwinds to ret_status_label there. */
        int hidx = cur_try_index(g);
        if (hidx < 0) {
            jit_emit_jcc_label(&g->e, JIT_CC_NE, g->ret_status_label);
        } else {
            if (g->func_call_err_count >= JIT_MAX_CALL_SITES) {
                g->failed = 1;
                return;
            }
            int ce = jit_label_new(&g->e);
            if (ce < 0) { g->failed = 1; return; }
            jit_emit_jcc_label(&g->e, JIT_CC_NE, ce);
            g->func_call_err_label[g->func_call_err_count] = ce;
            g->func_call_err_try[g->func_call_err_count] = hidx;
            g->func_call_err_count++;
        }
        jit_emit_inc_mem(&g->e, JIT_RBX,      /* rbx = shared ctx, saved by the callee */
                         (int)offsetof(BxNativeCtx, depth_left));
        if (rt == JIT_MATH_FLOAT)
            jit_emit_movq_xmm_gpr(&g->e, JIT_XMM0, JIT_RDX);
        else
            jit_emit_mov_rr(&g->e, JIT_RAX, JIT_RDX);
        return;
    }
    int ok_lbl  = jit_label_new(&g->e);
    int err_lbl = jit_label_new(&g->e);
    if (ok_lbl < 0 || err_lbl < 0) { g->failed = 1; return; }
    jit_emit_jcc_label(&g->e, JIT_CC_E, ok_lbl);
    jit_emit_cmp_imm8(&g->e, JIT_RAX, 1);
    jit_emit_jcc_label(&g->e, JIT_CC_E, err_lbl);
    if (g->limit_label >= 0) {
        /* P1: a native callee (or the loop body itself) returned status 4
           (time limit).  Release owned locals and return 4 to the runner;
           the VM call site raises the uncatchable limit error. */
        int not_lim = jit_label_new(&g->e);
        if (not_lim < 0) { g->failed = 1; return; }
        jit_emit_cmp_imm8(&g->e, JIT_RAX, 4);
        jit_emit_jcc_label(&g->e, JIT_CC_NE, not_lim);
        jit_emit_push_r(&g->e, JIT_RAX);
        loop_emit_release_locals(g, g->param_count);
        jit_emit_pop_r(&g->e, JIT_RAX);
        jit_emit_jmp_label(&g->e, g->ret_status_label);
        jit_label_bind(&g->e, not_lim);
    }
    if (g->call_err_count >= JIT_MAX_CALL_SITES) { g->failed = 1; return; }
    g->call_err_try[g->call_err_count] = cur_try_index(g);   /* A1 */
    g->call_err_label[g->call_err_count++] = err_lbl;
    /* status 3: propagate the exit code through the status out-parameter
       (ctx->exit_code was written by the callee in the shared ctx). */
    jit_emit_load_r_off(&g->e, JIT_RDX, JIT_RDI, g->ctx_slot);
    jit_emit_load_r_off(&g->e, JIT_RAX, JIT_RDX,
                        (int)offsetof(BxNativeCtx, exit_code));
    jit_emit_load_r_off(&g->e, JIT_RCX, JIT_RDI, g->status_off);
    jit_emit_store_r_off(&g->e, JIT_RCX, JIT_RAX, 0);
    jit_emit_mov_imm64(&g->e, JIT_RAX, 3);
    /* Gate 4: status 3 exits bypass the done-label sweep, so release the
       frame's owned NSTR slots here (no-op for function sites). */
    jit_emit_push_r(&g->e, JIT_RAX);
    loop_emit_release_locals(g, g->param_count);
    jit_emit_pop_r(&g->e, JIT_RAX);
    jit_emit_jmp_label(&g->e, g->ret_status_label);
    jit_label_bind(&g->e, ok_lbl);
    jit_emit_load_r_off(&g->e, JIT_RCX, JIT_RDI, g->ctx_slot);
    jit_emit_inc_mem(&g->e, JIT_RCX,
                     (int)offsetof(BxNativeCtx, depth_left));
    if (rt == JIT_MATH_FLOAT)
        jit_emit_movq_xmm_gpr(&g->e, JIT_XMM0, JIT_RDX);
    else
        jit_emit_mov_rr(&g->e, JIT_RAX, JIT_RDX);
}

/* ── Native JIT FFI: direct C call through the SysV x86-64 ABI ──────────────
   The type pass has already verified that every argument is exactly the
   declared FFI type and that the result type matches the declared return
   type, so no runtime type check is needed (any mismatch declined the site,
   leaving the call to the VM for identical results and errors).

   Arguments are evaluated left to right (an earlier argument's error fires
   first) and each result is pushed as one 64-bit slot, except for the
   single-argument fast path where the value stays in its result register
   (xmm0 for float, rax otherwise) and is staged directly into the first ABI
   argument register.  An int32 argument is range-checked immediately
   (INT32_MIN..INT32_MAX, signed compare); an out-of-range value jumps to a
   cold block that formats the exact VM message and either lands in an
   enclosing catch block or returns status 1 with err->msg/line/col, exactly
   like a VM error at the call site.  After all arguments are evaluated they
   are popped in reverse into their ABI registers: integer-class arguments
   (int32/int64/bool) fill rdi,rsi,rdx,rcx,r8,r9 in declaration order and
   float32/float64 arguments fill xmm0..; float32 values are narrowed with
   cvtsd2ss (the callee reads only the low 32 bits).  Only scalars cross the
   boundary; no BloomX pointer is ever visible to C (copy-in/copy-out only;
   native signatures have no `str` arguments and no `str` returns).

   The prologue sizes the frame so the frame base (rsp at base depth) is
   16-byte aligned, and all argument-slot pushes are popped before the call,
   so rsp satisfies the SysV rsp % 16 == 0 rule at the call without any
   per-call stack realignment.  rbx (loop error slot / function shared ctx)
   and the hot-local registers r12-r15 are callee-saved by the ABI and
   survive the call; allocated float hot locals (xmm3-xmm15, caller-saved)
   are spilled to their frame slots before the call and reloaded after it.
   The frame base (rdi) and, for loop sites, the env slot-pointer array
   (rsi) are reloaded from the frame afterwards.  The return value is
   converted per the declared return type:
   int32 sign-extended (movsxd), int64 as-is, float64 in xmm0, float32
   widened with cvtss2sd, bool normalized to 0/1. */
/* Gate 4: foreign calls with `str` arguments or a `str`/`none` return.
   Typecheck admits these in loop sites only (Q4) and rejects nested
   str-returning calls as foreign arguments (Q8), so every str operand is a
   borrowed pointer (literal / outer param / local slot) and scalars are
   evaluated with the normal expression codegen.  Arguments are stored in
   the outgoing args area (6 slots), then ffi_jit_call(ffi_ptr, argbits,
   &out_bits, &out_str) performs the copy-in, errno clear/snapshot and
   copy-out exactly like ffi_invoke.  A none passed to a str argument jumps
   to a cold block with the exact VM message; a str return is a fresh owned
   refcounted char* (NULL = none) and a none return has no payload. */
static void gen_foreign_call_strnone(MathGen *g, const JitCall *call,
                                     const JitOp *op, const char *name) {
    if ((g->site->kind != JIT_SITE_LOOP &&
         g->site->kind != JIT_SITE_FUNC) || g->args_off < 0) {
        g->failed = 1;
        return;
    }
    int base = g->args_off;

    for (int a = 0; a < call->argc; a++) {
        int root = g->site->kids[call->args_off + a];
        int at = tag_type_of(g, root);
        uint8_t want = call->ffi_arg_types[a];
        if (want == FFI_STR) {
            if (at != JIT_MATH_NSTR) { g->failed = 1; return; }
            gen_nstr(g, root);
            if (g->failed || g->e.overflow) return;
            int el = ffi_fail_label(g, 1, name, a + 1,
                                    ffi_func_param_name(call->ffi_ptr, a),
                                    op->line, op->col);
            if (g->failed || g->e.overflow) return;
            jit_emit_test_rr(&g->e, JIT_RAX);
            jit_emit_jcc_label(&g->e, JIT_CC_E, el);
            jit_emit_push_r(&g->e, JIT_RAX);
            continue;
        }
        if (want == FFI_HANDLE) {
            /* Gate 3a handle lift: token (0 = none) staged now, resolved to
               the live C pointer after every argument has been evaluated. */
            if (g->site->kind != JIT_SITE_LOOP) { g->failed = 1; return; }
            if (at == JIT_TY_NONE) {
                const JitOp *aop = &g->site->ops[root];
                if (aop->family != JOP_LIT || aop->subop != JLIT_NONE) {
                    g->failed = 1; return;
                }
                jit_emit_xor_rr(&g->e, JIT_RAX, JIT_RAX);
            } else if (at == JIT_TY_HANDLE) {
                const JitOp *aop = &g->site->ops[root];
                if (aop->family != JOP_VAR) { g->failed = 1; return; }
                int pi = var_slot(g, aop->a);
                if (pi < 0) { g->failed = 1; return; }
                emit_load_var(g, aop->a, pi);
            } else { g->failed = 1; return; }
            jit_emit_push_r(&g->e, JIT_RAX);
            continue;
        }
        int ok = (want == FFI_INT32 || want == FFI_INT64) ? (at == JIT_TY_INT)
               : (want == FFI_FLOAT32 || want == FFI_FLOAT64) ? (at == JIT_TY_FLOAT)
               : (want == FFI_BOOL) ? (at == JIT_TY_BOOL) : 0;
#if !BLOOMX_JIT_FLOAT
        if (want == FFI_FLOAT32 || want == FFI_FLOAT64) ok = 0;
#endif
        if (!ok) { g->failed = 1; return; }
        gen_expr(g, root, 0);
        if (g->failed || g->e.overflow) return;
        if (at == JIT_MATH_FLOAT)
            jit_emit_movq_gpr_xmm(&g->e, JIT_RAX, JIT_XMM0);
        if (want == FFI_INT32) {
            int el = ffi_range_label(g, name, a + 1, op->line, op->col);
            if (g->failed || g->e.overflow) return;
            jit_emit_mov_imm64(&g->e, JIT_RCX, 0x7FFFFFFFULL);
            jit_emit_cmp_rr(&g->e, JIT_RAX, JIT_RCX);
            jit_emit_jcc_label(&g->e, JIT_CC_G, el);
            jit_emit_mov_imm64(&g->e, JIT_RCX,
                               (uint64_t)(long long)INT32_MIN);
            jit_emit_cmp_rr(&g->e, JIT_RAX, JIT_RCX);
            jit_emit_jcc_label(&g->e, JIT_CC_L, el);
        }
        jit_emit_push_r(&g->e, JIT_RAX);
    }
    /* Pop the evaluated arguments into the outgoing slot array in reverse
       (argc-1 .. 0) so a later argument that itself makes an FFI call cannot
       clobber an earlier argument's slot. */
    for (int a = (int)call->argc - 1; a >= 0; a--) {
        jit_emit_pop_r(&g->e, JIT_RAX);
        jit_emit_store_r_off(&g->e, JIT_RDI, JIT_RAX, base + 8 * a);
    }

    /* Gate 3a handle lift: after all arguments are evaluated (and stored),
       resolve each handle token to its live C pointer in argument order.
       Token 0 (none) stays 0 (NULL); an invalid token jumps to the cold
       block with the exact VM message. */
    for (int a = 0; a < call->argc; a++) {
        if (call->ffi_arg_types[a] != FFI_HANDLE) continue;
        int off = base + 8 * a;
        jit_emit_load_r_off(&g->e, JIT_RAX, JIT_RDI, off);
        if (!emit_resolve_handle_in_rax(g, call, a, op->line, op->col, name))
            return;
        jit_emit_store_r_off(&g->e, JIT_RDI, JIT_RAX, off);
    }

    /* ffi_jit_call leaves *out_str untouched when C returns NULL, so both
       output slots are zeroed first. */
    jit_emit_xor_rr(&g->e, JIT_RAX, JIT_RAX);
    jit_emit_store_r_off(&g->e, JIT_RDI, JIT_RAX, base + 48);
    jit_emit_store_r_off(&g->e, JIT_RDI, JIT_RAX, base + 56);

    emit_spill_fregs(g, JIT_RDI);
    jit_emit_store_rbp_disp8(&g->e, JIT_RSP, -8);
    jit_emit_and_rsp_imm8(&g->e, 0xF0);
    jit_emit_mov_imm64(&g->e, JIT_RDI, (uint64_t)(uintptr_t)call->ffi_ptr);
    jit_emit_lea_rbp(&g->e, JIT_RSI, base - g->frame_size);
    jit_emit_lea_rbp(&g->e, JIT_RDX, base + 48 - g->frame_size);
    jit_emit_lea_rbp(&g->e, JIT_RCX, base + 56 - g->frame_size);
    jit_emit_call_abs(&g->e, (void *)(uintptr_t)ffi_jit_call);
    jit_emit_load_rbp_disp8(&g->e, JIT_RSP, -8);
    jit_emit_lea_rbp(&g->e, JIT_RDI, -g->frame_size);
    emit_reload_fregs(g, JIT_RDI);
    if (g->slots_slot >= 0)
        jit_emit_load_r_off(&g->e, JIT_RSI, JIT_RDI, g->slots_slot);

    int ok_lbl = jit_label_new(&g->e);
    if (ok_lbl < 0) { g->failed = 1; return; }
    jit_emit_test_rr(&g->e, JIT_RAX);
    jit_emit_jcc_label(&g->e, JIT_CC_E, ok_lbl);
    jit_emit_cmp_imm8(&g->e, JIT_RAX, 1);
    int oom = ffi_fail_label(g, 2, name, 0, NULL, op->line, op->col);
    if (g->failed || g->e.overflow) return;
    jit_emit_jcc_label(&g->e, JIT_CC_E, oom);
    /* F5: status 3 = a BloomX callback invoked by C raised; the message was
       stashed by ffi_jit_call for this cold block. */
    jit_emit_cmp_imm8(&g->e, JIT_RAX, 3);
    int cb = ffi_fail_label(g, 5, name, 0, NULL, op->line, op->col);
    if (g->failed || g->e.overflow) return;
    jit_emit_jcc_label(&g->e, JIT_CC_E, cb);
    int nx = fail_label(g, "foreign calls are only supported on x86-64",
                        op->line, op->col);
    if (g->failed || g->e.overflow) return;
    jit_emit_jmp_label(&g->e, nx);
    jit_label_bind(&g->e, ok_lbl);

    if (call->ffi_ret_type == FFI_STR) {
        jit_emit_load_r_off(&g->e, JIT_RAX, JIT_RDI, base + 56);
    } else if (call->ffi_ret_type == FFI_NONE) {
        jit_emit_xor_rr(&g->e, JIT_RAX, JIT_RAX);
    } else {
        /* Scalar returns come back in out_bits already converted: int32
           sign-extended, float32 widened to double, bool normalized. */
        jit_emit_load_r_off(&g->e, JIT_RAX, JIT_RDI, base + 48);
        if (call->ffi_ret_type == FFI_FLOAT32 ||
            call->ffi_ret_type == FFI_FLOAT64)
            jit_emit_movq_xmm_gpr(&g->e, JIT_XMM0, JIT_RAX);
    }
}

/* Phase 3: does this pure argument expression contain a call (native or
   foreign) or any other op that could reuse the frame's outgoing-argument
   area?  Only pure scalar expressions qualify for frame-slot argument
   staging; anything nested or unknown uses the machine-stack path. */
static int expr_has_call(const JitSite *s, int i, int depth) {
    if (!s || i < 0 || i >= s->op_count || depth > 128) return 1;
    const JitOp *op = &s->ops[i];
    switch (op->family) {
    case JOP_LIT:
    case JOP_VAR:
        return 0;
    case JOP_UNARY:
    case JOP_CONV:
        return expr_has_call(s, op->a, depth + 1);
    case JOP_ARITH:
    case JOP_CMP:
    case JOP_LOGIC:
        return expr_has_call(s, op->a, depth + 1) ||
               expr_has_call(s, op->b, depth + 1);
    case JOP_INDEX:
        return expr_has_call(s, op->b, depth + 1);
    default:
        return 1;
    }
}

static void gen_foreign_call(MathGen *g, int i) {
    if (g->failed || g->e.overflow) return;
    const JitOp *op = &g->site->ops[i];
    if (op->a >= (uint16_t)g->site->call_count) { g->failed = 1; return; }
    const JitCall *call = &g->site->calls[op->a];
    /* The declared name lives in the retained FfiFunc (not in the site's
       names pool, which a function-body site frees after compilation). */
    const char *name = call->ffi_name ? call->ffi_name : "?";
    if (call->state != JIT_CALL_FOREIGN || !call->ffi_sym ||
        call->argc > JIT_MAX_CALL_ARGS || call->argc != call->ffi_argc ||
        (int)call->args_off + (int)call->argc > g->site->kid_count) {
        g->failed = 1;
        return;
    }
    int is_loop = g->site->kind == JIT_SITE_LOOP;
    int rt = tag_type_of(g, i);
    uint8_t rft = call->ffi_ret_type;
    /* Gate 4 (Q6/Q7): calls with any `str` argument or a `str`/`none`
       return take the ffi_jit_call helper path; scalar-only calls keep the
       direct SysV ABI path below unchanged. */
    int has_sn = (rft == FFI_STR || rft == FFI_NONE);
    for (int a = 0; a < call->argc; a++)
        if (call->ffi_arg_types[a] == FFI_STR) has_sn = 1;
    if (has_sn) { gen_foreign_call_strnone(g, call, op, name); return; }
    int ret_ok = (rt == JIT_MATH_INT && (rft == FFI_INT32 || rft == FFI_INT64))
              || (rt == JIT_MATH_FLOAT && (rft == FFI_FLOAT32 || rft == FFI_FLOAT64))
              || (rt == JIT_MATH_BOOL && rft == FFI_BOOL)
              || (rt == JIT_TY_HANDLE && rft == FFI_HANDLE);
#if !BLOOMX_JIT_FLOAT
    if (rt == JIT_MATH_FLOAT ||
        rft == FFI_FLOAT32 || rft == FFI_FLOAT64) ret_ok = 0;
#endif
    if (!ret_ok) { g->failed = 1; return; }

    /* Gate 4: resolve the errno cell once at compile time; the call below
       clears and snapshots it with direct memory ops instead of two helper
       calls (and their __errno_location calls) per invocation. */
    int *errno_cell = ffi_errno_cell(call->ffi_ptr);
    int *last_errno_cell = ffi_last_errno_cell();

    /* ABI register assignment.  Count integer-class and float arguments so
       both register sequences can be filled by popping in reverse order.
       This runs before any argument is evaluated so the single-argument
       fast path (below) already knows the ABI slot. */
    static const JitReg iregs[6] = { JIT_RDI, JIT_RSI, JIT_RDX,
                                     JIT_RCX, JIT_R8, JIT_R9 };
    int islot[JIT_MAX_CALL_ARGS];
    int ic = 0, fc = 0;
    for (int a = 0; a < call->argc; a++) {
        uint8_t want = call->ffi_arg_types[a];
        if (want == FFI_FLOAT32 || want == FFI_FLOAT64)
            islot[a] = fc++;
        else if (want == FFI_INT32 || want == FFI_INT64 || want == FFI_BOOL ||
                 want == FFI_HANDLE)
            islot[a] = ic++;
        else { g->failed = 1; return; }
    }
    if (ic > 6 || fc > 6) { g->failed = 1; return; }

    /* One argument is the common libm shape: its value already sits in the
       result register (xmm0 for float, rax otherwise), which is also its
       ABI argument register, so no push/pop staging is needed. */
    int single = (call->argc == 1);

    /* Phase 3 tuning: multi-argument calls whose arguments are all pure
       scalar expressions (no nested call that could reuse the outgoing
       argument area) stage their evaluated values in the frame's outgoing
       argument area instead of pushing/popping the machine stack.  This
       removes the stack padding dance, the rsp-relative handle fixups and
       keeps rsp at the aligned frame base through the call. */
    int fstage = 0;
    if (!single && g->args_off >= 0 && call->argc <= JIT_MAX_CALL_ARGS) {
        fstage = 1;
        for (int a = 0; a < call->argc && fstage; a++) {
            int root = g->site->kids[call->args_off + a];
            if (expr_has_call(g->site, root, 0)) fstage = 0;
        }
    }
    int fbase = g->args_off;

    /* Evaluate the arguments left to right; check int32 ranges before the
       value is pushed (rax still holds it for the cold block). */
    for (int a = 0; a < call->argc; a++) {
        int root = g->site->kids[call->args_off + a];
        int at = tag_type_of(g, root);
        uint8_t want = call->ffi_arg_types[a];
        if (want == FFI_HANDLE) {
            /* Gate 3a handle lift: token 0 for none, else the handle
               parameter's token; resolved to a C pointer after all args. */
            if (!is_loop) { g->failed = 1; return; }
            if (at == JIT_TY_NONE) {
                const JitOp *aop = &g->site->ops[root];
                if (aop->family != JOP_LIT || aop->subop != JLIT_NONE) {
                    g->failed = 1; return;
                }
                jit_emit_xor_rr(&g->e, JIT_RAX, JIT_RAX);
            } else if (at == JIT_TY_HANDLE) {
                const JitOp *aop = &g->site->ops[root];
                if (aop->family != JOP_VAR) { g->failed = 1; return; }
                int pi = var_slot(g, aop->a);
                if (pi < 0) { g->failed = 1; return; }
                emit_load_var(g, aop->a, pi);
            } else { g->failed = 1; return; }
            if (single) continue;
            if (fstage) {
                jit_emit_store_r_off(&g->e, JIT_RDI, JIT_RAX, fbase + 8 * a);
                continue;
            }
            jit_emit_push_r(&g->e, JIT_RAX);
            continue;
        }
        int ok = (want == FFI_INT32 || want == FFI_INT64) ? (at == JIT_TY_INT)
               : (want == FFI_FLOAT32 || want == FFI_FLOAT64) ? (at == JIT_TY_FLOAT)
               : (want == FFI_BOOL) ? (at == JIT_TY_BOOL) : 0;
#if !BLOOMX_JIT_FLOAT
        if (want == FFI_FLOAT32 || want == FFI_FLOAT64) ok = 0;
#endif
        if (!ok) { g->failed = 1; return; }
        gen_expr(g, root, 0);
        if (g->failed || g->e.overflow) return;
        if (want == FFI_INT32) {
            int el = ffi_range_label(g, name, a + 1, op->line, op->col);
            if (g->failed || g->e.overflow) return;
            /* int32 range check in two instructions: valid iff the value
               equals the sign extension of its low 32 bits.  rax keeps
               the offending value for the cold error block. */
            jit_emit_movsxd(&g->e, JIT_RCX, JIT_RAX);
            jit_emit_cmp_rr(&g->e, JIT_RCX, JIT_RAX);
            jit_emit_jcc_label(&g->e, JIT_CC_NE, el);
        }
        if (single) continue;            /* stays in xmm0 / rax */
        if (at == JIT_MATH_FLOAT)
            jit_emit_movq_gpr_xmm(&g->e, JIT_RAX, JIT_XMM0);
        if (fstage)
            jit_emit_store_r_off(&g->e, JIT_RDI, JIT_RAX, fbase + 8 * a);
        else
            jit_emit_push_r(&g->e, JIT_RAX);
    }

    /* Gate 3a handle lift: resolve handle tokens only after every argument
       has been evaluated, matching the VM's argument-before-validation
       order.  A non-single argument `a` sits at [frame base - 8*(a+1)]. */
    for (int a = 0; a < call->argc; a++) {
        if (call->ffi_arg_types[a] != FFI_HANDLE) continue;
        if (single) {
            if (!emit_resolve_handle_in_rax(g, call, a, op->line, op->col,
                                            name))
                return;
        } else if (fstage) {
            int off = fbase + 8 * a;
            jit_emit_load_r_off(&g->e, JIT_RAX, JIT_RDI, off);
            if (!emit_resolve_handle_in_rax(g, call, a, op->line, op->col,
                                            name))
                return;
            jit_emit_store_r_off(&g->e, JIT_RDI, JIT_RAX, off);
        } else {
            /* The arguments sit on the machine stack above any enclosing
               expression temporaries: arg a is at rsp + 8*(argc-1-a).
               Address it through rcx (load_r_off/store_r_off cannot use rsp
               as a base) and recompute after the helper call, which may
               clobber rcx but preserves rsp. */
            int off = 8 * ((int)call->argc - 1 - a);
            jit_emit_mov_rr(&g->e, JIT_RCX, JIT_RSP);
            jit_emit_load_r_off(&g->e, JIT_RAX, JIT_RCX, off);
            if (!emit_resolve_handle_in_rax(g, call, a, op->line, op->col,
                                            name))
                return;
            jit_emit_mov_rr(&g->e, JIT_RCX, JIT_RSP);
            jit_emit_store_r_off(&g->e, JIT_RCX, JIT_RAX, off);
        }
    }

    /* Float hot locals are caller-saved: spill before argument staging can
       overwrite rdi (the frame base is still in rdi here). */
    emit_spill_fregs(g, JIT_RDI);

    /* Stage every argument on the stack (a single argument is still in
       rax/xmm0), padding to an even number of slots so rsp stays 16-byte
       aligned for the errno helper call.  The helper arguments live on the
       stack, not in registers, so the helpers may clobber the ABI regs. */
    if (single) {
        uint8_t want = call->ffi_arg_types[0];
        if (want == FFI_FLOAT32 || want == FFI_FLOAT64)
            jit_emit_movq_gpr_xmm(&g->e, JIT_RAX, JIT_XMM0);
        jit_emit_push_r(&g->e, JIT_RAX);
    }
    if (rft == FFI_HANDLE) {
        /* Gate 3a: reserve one handle-table slot before C runs (VM order),
           so registering a returned pointer cannot fail after the call. */
        emit_preserved_call(g, (void *)(uintptr_t)bx_jit_ffi_handle_reserve);
        if (g->failed || g->e.overflow) return;
        int oomh = ffi_fail_label(g, 4, name, 0, NULL, op->line, op->col);
        if (g->failed || g->e.overflow) return;
        jit_emit_test_rr(&g->e, JIT_RAX);
        jit_emit_jcc_label(&g->e, JIT_CC_NE, oomh);
    }
    int pad = fstage ? 0 : (call->argc & 1);
    if (pad) jit_emit_sub_rsp(&g->e, 8);

    if (pad) jit_emit_add_rsp(&g->e, 8);
    if (fstage) {
        /* Load the staged values from the frame argument area.  rdi is the
           frame base, so the argument destined for rdi (islot 0) is moved
           last, after every other load has completed. */
        for (int a = call->argc - 1; a >= 0; a--) {
            uint8_t want = call->ffi_arg_types[a];
            int is_fl = (want == FFI_FLOAT32 || want == FFI_FLOAT64);
            if (!is_fl && islot[a] == 0) continue;
            jit_emit_load_r_off(&g->e, JIT_RAX, JIT_RDI, fbase + 8 * a);
            if (is_fl) {
                JitXmm xm = (JitXmm)islot[a];
                jit_emit_movq_xmm_gpr(&g->e, xm, JIT_RAX);
                if (want == FFI_FLOAT32)
                    jit_emit_cvtsd2ss(&g->e, xm, xm);
            } else {
                jit_emit_mov_rr(&g->e, iregs[islot[a]], JIT_RAX);
            }
        }
        for (int a = 0; a < call->argc; a++) {
            uint8_t want = call->ffi_arg_types[a];
            if (want == FFI_FLOAT32 || want == FFI_FLOAT64 ||
                islot[a] != 0) continue;
            jit_emit_load_r_off(&g->e, JIT_RAX, JIT_RDI, fbase + 8 * a);
            jit_emit_mov_rr(&g->e, JIT_RDI, JIT_RAX);
            break;
        }
    } else {
        for (int a = call->argc - 1; a >= 0; a--) {
            jit_emit_pop_r(&g->e, JIT_RAX);
            uint8_t want = call->ffi_arg_types[a];
            if (want == FFI_FLOAT32 || want == FFI_FLOAT64) {
                JitXmm xm = (JitXmm)islot[a];
                jit_emit_movq_xmm_gpr(&g->e, xm, JIT_RAX);
                if (want == FFI_FLOAT32)
                    jit_emit_cvtsd2ss(&g->e, xm, xm);
            } else {
                jit_emit_mov_rr(&g->e, iregs[islot[a]], JIT_RAX);
            }
        }
    }

    /* Clear errno before the C call, exactly as ffi_invoke does, so a
       following ffi.errno() never reports stale state.  r10 is scratch and
       not an ABI argument register. */
    jit_emit_mov_imm64(&g->e, JIT_R10, (uint64_t)(uintptr_t)errno_cell);
    jit_emit_store_imm32(&g->e, JIT_R10, 0);

    /* rsp is 16-byte aligned here (the prologue keeps the frame base aligned
       and every argument slot is popped).  Call the resolved symbol directly,
       then snapshot errno with the C result left in rax/xmm0 untouched. */
    jit_emit_call_abs(&g->e, call->ffi_sym);
    jit_emit_mov_imm64(&g->e, JIT_R10, (uint64_t)(uintptr_t)errno_cell);
    jit_emit_load_r32_off(&g->e, JIT_R10, JIT_R10, 0);
    jit_emit_mov_imm64(&g->e, JIT_R11, (uint64_t)(uintptr_t)last_errno_cell);
    jit_emit_store_r32(&g->e, JIT_R11, JIT_R10);
    if (rft == FFI_FLOAT32 || rft == FFI_FLOAT64)
        jit_emit_movq_gpr_xmm(&g->e, JIT_RAX, JIT_XMM0);

    /* Restore the frame base (rdi) and reload the spilled float hot locals
       and (loop sites) the env slot-pointer array. */
    jit_emit_lea_rbp(&g->e, JIT_RDI, -g->frame_size);
    emit_reload_fregs(g, JIT_RDI);                        /* restore float hot locals */
    if (is_loop)
        jit_emit_load_r_off(&g->e, JIT_RSI, JIT_RDI, g->slots_slot);

    /* Gate 3a handle lift: a handle-returning call yields a token (0 = none
       for a NULL C pointer); the handle-table slot was reserved before the
       call so registration cannot fail. */
    if (rft == FFI_HANDLE) {
        int zl = jit_label_new(&g->e);
        if (zl < 0) { g->failed = 1; return; }
        jit_emit_test_rr(&g->e, JIT_RAX);
        jit_emit_jcc_label(&g->e, JIT_CC_E, zl);
        emit_preserved_call_ptr_arg(g,
                                    (void *)(uintptr_t)bx_jit_ffi_handle_register);
        if (g->failed || g->e.overflow) return;
        jit_label_bind(&g->e, zl);
    }

    /* Convert the C return value to the typed result convention. */
    if (rft == FFI_INT32) {
        jit_emit_movsxd(&g->e, JIT_RAX, JIT_RAX);
    } else if (rft == FFI_FLOAT32) {
        jit_emit_cvtss2sd(&g->e, JIT_XMM0, JIT_XMM0);
    } else if (rft == FFI_BOOL) {
        jit_emit_movzx_r8(&g->e, JIT_RAX, JIT_RAX);
        jit_emit_test_rr(&g->e, JIT_RAX);
        jit_emit_setcc(&g->e, JIT_CC_NE, JIT_RAX);
        jit_emit_movzx_r8(&g->e, JIT_RAX, JIT_RAX);
    }
    /* FFI_INT64 and FFI_FLOAT64 need no conversion. */
}

static void gen_call(MathGen *g, int i) {
    if (g->failed || g->e.overflow) return;
    const JitOp *op = &g->site->ops[i];
    if (op->a >= g->site->call_count) {
        g->failed = 1;
        return;
    }
    if (g->site->calls[op->a].state == JIT_CALL_NATIVE) {
        gen_native_call(g, i);
        return;
    }
    if (g->site->calls[op->a].state == JIT_CALL_FOREIGN) {
        gen_foreign_call(g, i);
        return;
    }
    /* Item 9b loop sites, A6 function-body sites. */
    if (g->site->kind != JIT_SITE_LOOP && g->site->kind != JIT_SITE_FUNC) {
        g->failed = 1;
        return;
    }
    const JitCall *call = &g->site->calls[op->a];
    if (call->state != JIT_CALL_INLINED || call->argc > JIT_MAX_CALL_ARGS ||
        call->body_root < call->exp_start || call->body_root >= call->exp_end) {
        g->failed = 1;
        return;
    }
    int rt = tag_type_of(g, i);
    if (rt != JIT_MATH_INT && rt != JIT_MATH_FLOAT && rt != JIT_MATH_BOOL) {
        g->failed = 1;
        return;
    }
    for (int k = 0; k < call->argc; k++) {
        int root = g->site->kids[call->args_off + k];
        int at = tag_type_of(g, root);
        int pv = call->param_vars[k];
        if (pv < 0 || pv >= g->param_count ||
            !jit_site_var_is_local(g->site, pv) ||
            (at != JIT_MATH_INT && at != JIT_MATH_FLOAT &&
             at != JIT_MATH_BOOL)) {
            g->failed = 1;
            return;
        }
        if (at == JIT_MATH_FLOAT && try_store_acc_float(g, pv, root)) {
            if (g->failed || g->e.overflow) return;
            continue;
        }
        /* Item 9c tuning: an argument that is a plain variable moves straight
           into the inlined parameter (register or frame slot) instead of
           going through rax. */
        if (at != JIT_MATH_FLOAT) {
            const JitOp *aop = &g->site->ops[root];
            if (aop->family == JOP_VAR) {
                int avi = (int)aop->a;
                int api = var_slot(g, avi);
                if (api >= 0) {
                    int sr = (avi >= 0 && avi < JIT_MAX_PARAMS) ? g->var_reg[avi] : -1;
                    int dr = (pv >= 0 && pv < JIT_MAX_PARAMS) ? g->var_reg[pv] : -1;
                    if (dr >= 0 && sr >= 0) {
                        if (dr != sr)
                            jit_emit_mov_rr(&g->e, (JitReg)dr, (JitReg)sr);
                        continue;
                    }
                    if (dr >= 0) {
                        jit_emit_load_r_off(&g->e, (JitReg)dr, JIT_RDI, 8 * api);
                        continue;
                    }
                    if (sr >= 0) {
                        jit_emit_store_r_off(&g->e, JIT_RDI, (JitReg)sr, 8 * pv);
                        continue;
                    }
                }
            }
        }
        gen_expr(g, root, 0);
        if (g->failed || g->e.overflow) return;
        if (at == JIT_MATH_FLOAT)
            emit_store_var_float(g, pv, pv);
        else
            emit_store_var(g, pv, pv);
    }
    int end_lbl = jit_label_new(&g->e);
    if (end_lbl < 0) { g->failed = 1; return; }
    int saved_ret = g->inline_ret_label;
    g->inline_ret_label = end_lbl;
    loop_gen_stmt(g, call->body_root);
    g->inline_ret_label = saved_ret;
    if (g->failed || g->e.overflow) return;
    jit_label_bind(&g->e, end_lbl);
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
            emit_load_var(g, op->a, pi);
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

        case JOP_CALL:              /* item 9b: int result of an inlined call */
            gen_call(g, i);
            return;

        case JOP_LOGIC:             /* Polish 2: short-circuit and/or, int result */
            gen_logic(g, i);
            return;

        /* ── JIT loop-body batch, item 9a: numeric builtins (int result) ──
           abs keeps int; floor/ceil/num.round always go through double and
           a C cast, like the VM (floor(INT64_MAX) is INT64_MIN there too,
           and floor(int) first converts to double).  The libm call needs
           the caller-saved loop registers preserved (emit_preserved_call). */
        case JOP_BUILTIN: {
            if (op->subop == JBI_ERRNO) {
                /* Gate 4: ffi.errno() — the errno snapshot is read through a
                   C call, so preserve rdi/rsi and the float hot locals while
                   rax returns the int.  Sign-extend like the VM's
                   val_int((long long)ffi_read_errno()). */
                emit_preserved_call(g, (void *)(uintptr_t)ffi_read_errno);
                jit_emit_movsxd(&g->e, JIT_RAX, JIT_RAX);
                return;
            }
            if (op->subop == JBI_ABS) {
                gen_int(g, op->a);
                int ok = jit_label_new(&g->e);
                if (ok < 0) { g->failed = 1; return; }
                jit_emit_cmp_imm8(&g->e, JIT_RAX, 0);
                jit_emit_jcc_label(&g->e, JIT_CC_GE, ok);
                jit_emit_neg_r(&g->e, JIT_RAX);
                jit_label_bind(&g->e, ok);
                return;
            }
            /* A7: len(xs) of a list variable (loop sites: rsi slot-pointer
               array) or list parameter (function sites: rdi frame slot holds
               the borrowed BloomValue*).  The u32 len at offset 16 is loaded
               zero-extended, exactly the VM's val_int(v.list.len). */
            if (op->subop == JBI_LEN &&
                (g->site->kind == JIT_SITE_LOOP ||
                 g->site->kind == JIT_SITE_FUNC) &&
                tag_type_of(g, op->a) == JIT_MATH_NSTR) {
                /* Gate 4: len(str) counts UTF-8 code points like the VM's
                   bx_str_chars.  A str-returning call can yield none (NULL)
                   at run time; len(none) raises the VM's message.  An owned
                   result is released after its length is read. */
                int owned = expr_owned_nstr(g, op->a);
                gen_nstr(g, op->a);
                if (g->failed || g->e.overflow) return;
                int null_lbl = fail_label(g, "len() requires list or str",
                                          op->line, op->col);
                if (g->failed || g->e.overflow) return;
                jit_emit_test_rr(&g->e, JIT_RAX);
                jit_emit_jcc_label(&g->e, JIT_CC_E, null_lbl);
                void *len_fn = owned ? (void *)(uintptr_t)bx_jit_str_len_owned
                                     : (void *)(uintptr_t)bx_str_chars;
                emit_call_rax_arg(g, len_fn);
                return;
            }
            if (op->subop == JBI_STR_BYTES &&
                (g->site->kind == JIT_SITE_LOOP ||
                 g->site->kind == JIT_SITE_FUNC) &&
                tag_type_of(g, op->a) == JIT_MATH_NSTR) {
                /* P4: str.bytes(s) — byte length from BxStrHdr.len, like the
                   VM's OP_STR_BYTES.  A str-returning call can yield none
                   (NULL) at run time; str.bytes(none) raises the VM's
                   message.  An owned result is released after its length is
                   read. */
                int owned = expr_owned_nstr(g, op->a);
                gen_nstr(g, op->a);
                if (g->failed || g->e.overflow) return;
                int null_lbl = fail_label(g, "str.bytes() requires a string",
                                          op->line, op->col);
                if (g->failed || g->e.overflow) return;
                jit_emit_test_rr(&g->e, JIT_RAX);
                jit_emit_jcc_label(&g->e, JIT_CC_E, null_lbl);
                void *bytes_fn = owned
                                     ? (void *)(uintptr_t)bx_jit_str_bytes_owned
                                     : (void *)(uintptr_t)bx_str_byte_len;
                emit_call_rax_arg(g, bytes_fn);
                return;
            }
            if (op->subop == JBI_LIST_AT) {
                gen_list_at(g, i, 0);
                return;
            }
            if (op->subop == JBI_LEN) {
                const JitOp *aop = &g->site->ops[op->a];
                if (aop->family != JOP_VAR || jit_site_var_is_local(g->site, aop->a) ||
                    aop->a >= (uint16_t)g->param_count ||
                    g->params[aop->a].list_elem == 0 ||
                    (g->site->kind != JIT_SITE_FUNC &&
                     g->site->kind != JIT_SITE_LOOP)) {
                    g->failed = 1;
                    return;
                }
                if (g->site->kind == JIT_SITE_FUNC)
                    jit_emit_load_r_off(&g->e, JIT_RCX, JIT_RDI, 8 * aop->a);
                else
                    jit_emit_load_r_off(&g->e, JIT_RCX, JIT_RSI, 8 * aop->a);
                jit_emit_load_r32_off(&g->e, JIT_RAX, JIT_RCX, 16);  /* len (u32) */
                return;
            }
            if (op->subop == JBI_FLOOR || op->subop == JBI_CEIL ||
                op->subop == JBI_ROUND) {
                gen_arg_double(g, op->a);
                void *fn = (op->subop == JBI_FLOOR)
                               ? (void *)(uintptr_t)floor
                           : (op->subop == JBI_CEIL)
                               ? (void *)(uintptr_t)ceil
                               : (void *)(uintptr_t)round;
                emit_preserved_call(g, fn);
                jit_emit_cvttsd2si(&g->e, JIT_RAX, JIT_XMM0);
                return;
            }
            g->failed = 1;
            return;
        }

        case JOP_UNARY: {
            gen_int(g, op->a);
            jit_emit_neg_r(&g->e, JIT_RAX);
            int fail = fail_label(g, "integer overflow in unary '-'",
                                  op->line, op->col);
            jit_emit_jcc_label(&g->e, JIT_CC_O, fail);
            return;
        }

        case JOP_ARITH: {
            uint8_t sub = op->subop;
            IntLeafOp ro = int_leaf_op(g, op->b);
            if (sub != JAR_DIV && sub != JAR_MOD && ro.kind != 0) {
                /* ADD/SUB/MUL with a direct leaf on the right: the leaf is
                   pure (cannot raise or change any variable), so evaluating
                   L first and then applying the leaf directly preserves
                   left-to-right error order while skipping the push/pop
                   round trip and the materialization of the literal. */
                gen_int(g, op->a);                      /* rax = L */
                if (g->failed || g->e.overflow) return;
                const char *msg = (sub == JAR_ADD) ? "integer overflow in addition"
                                : (sub == JAR_SUB) ? "integer overflow in subtraction"
                                                   : "integer overflow in multiplication";
                if (ro.kind == 3) {
                    if (sub == JAR_ADD)
                        jit_emit_add_imm32(&g->e, JIT_RAX, ro.imm);
                    else if (sub == JAR_SUB)
                        jit_emit_sub_imm32(&g->e, JIT_RAX, ro.imm);
                    else
                        jit_emit_imul_imm32(&g->e, JIT_RAX, JIT_RAX, ro.imm);
                } else {
                    JitReg src;
                    if (ro.kind == 1) {
                        src = (JitReg)ro.reg;
                    } else {
                        jit_emit_load_r_off(&g->e, JIT_RCX, JIT_RDI, ro.off);
                        src = JIT_RCX;
                    }
                    if (sub == JAR_ADD)
                        jit_emit_add_rr(&g->e, JIT_RAX, src);
                    else if (sub == JAR_SUB)
                        jit_emit_sub_rr(&g->e, JIT_RAX, src);
                    else
                        jit_emit_imul_rr(&g->e, JIT_RAX, src);
                }
                jit_emit_jcc_label(&g->e, JIT_CC_O,
                    fail_label(g, msg, op->line, op->col));
                return;
            }
            if (sub == JAR_DIV || sub == JAR_MOD) {
                int is_mod = (sub == JAR_MOD);
                int zero = fail_label(g, is_mod ? "modulo by zero" : "division by zero",
                                      op->line, op->col);
                int ovf  = fail_label(g, is_mod ? "integer overflow in modulo"
                                                : "integer overflow in division",
                                      op->line, op->col);
                if (ro.kind == 3) {
                    /* Constant divisor: L runs first (it may raise), then
                       the constant is known so the checks the constant
                       cannot trigger are omitted (only 0 needs the zero
                       error, only -1 can overflow on LLONG_MIN). */
                    gen_int(g, op->a);                  /* rax = L */
                    if (g->failed || g->e.overflow) return;
                    if (ro.imm == 0) {
                        jit_emit_jmp_label(&g->e, zero);
                        return;
                    }
                    jit_emit_mov_imm64(&g->e, JIT_RCX, (uint64_t)(long long)ro.imm);
                    if (ro.imm == -1) {
                        jit_emit_mov_imm64(&g->e, JIT_RDX, 0x8000000000000000ULL);
                        jit_emit_cmp_rr(&g->e, JIT_RAX, JIT_RDX);
                        jit_emit_jcc_label(&g->e, JIT_CC_E, ovf);
                    }
                    jit_emit_cqo(&g->e);
                    jit_emit_idiv_r(&g->e, JIT_RCX);
                    if (is_mod)
                        jit_emit_mov_rr(&g->e, JIT_RAX, JIT_RDX);
                    return;
                }
                int ok = jit_label_new(&g->e);
                if (ro.kind == 1 || ro.kind == 2) {
                    /* Divisor is a pure leaf: load it straight into rcx. */
                    gen_int(g, op->a);                  /* rax = L */
                    if (g->failed || g->e.overflow) return;
                    if (ro.kind == 1)
                        jit_emit_mov_rr(&g->e, JIT_RCX, (JitReg)ro.reg);
                    else
                        jit_emit_load_r_off(&g->e, JIT_RCX, JIT_RDI, ro.off);
                } else {
                    gen_int(g, op->a);                  /* rax = L */
                    jit_emit_push_r(&g->e, JIT_RAX);
                    gen_int(g, op->b);                  /* rax = R */
                    jit_emit_mov_rr(&g->e, JIT_RCX, JIT_RAX);   /* rcx = R */
                    jit_emit_pop_r(&g->e, JIT_RAX);             /* rax = L */
                }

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
                return;
            }
            /* ADD/SUB/MUL with a complex right operand: evaluate L, push it
               across the evaluation of R, then combine (error order L then
               R, then the arithmetic). */
            gen_int(g, op->a);                          /* rax = L */
            jit_emit_push_r(&g->e, JIT_RAX);
            gen_int(g, op->b);                          /* rax = R */
            jit_emit_mov_rr(&g->e, JIT_RCX, JIT_RAX);   /* rcx = R */
            jit_emit_pop_r(&g->e, JIT_RAX);             /* rax = L */
            if (sub == JAR_ADD) {
                jit_emit_add_rr(&g->e, JIT_RAX, JIT_RCX);
                jit_emit_jcc_label(&g->e, JIT_CC_O,
                    fail_label(g, "integer overflow in addition", op->line, op->col));
            } else if (sub == JAR_SUB) {
                jit_emit_sub_rr(&g->e, JIT_RAX, JIT_RCX);
                jit_emit_jcc_label(&g->e, JIT_CC_O,
                    fail_label(g, "integer overflow in subtraction", op->line, op->col));
            } else {
                jit_emit_imul_rr(&g->e, JIT_RAX, JIT_RCX);
                jit_emit_jcc_label(&g->e, JIT_CC_O,
                    fail_label(g, "integer overflow in multiplication", op->line, op->col));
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
            int off = fconst_off(g, op->a);
            if (off >= 0) {
                jit_emit_movsd_load_off(&g->e, JIT_XMM0, JIT_RDI, off);
                return;
            }
            uint64_t bits = g->site->consts[op->a];
            jit_emit_mov_imm64(&g->e, JIT_RAX, bits);
            jit_emit_movq_xmm_gpr(&g->e, JIT_XMM0, JIT_RAX);
            return;
        }

        case JOP_VAR: {
            int pi = var_slot(g, op->a);
            if (pi < 0) { g->failed = 1; return; }
            int xr = fvar_reg(g, op->a);
            if (xr >= 0) jit_emit_movsd_xmm_xmm(&g->e, JIT_XMM0, (JitXmm)xr);
            else if (!fst_live(g, pi))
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

        case JOP_CALL:              /* item 9b: float result of an inlined call */
            gen_call(g, i);
            return;

        case JOP_LOGIC:             /* Polish 2: short-circuit and/or, float result */
            gen_logic(g, i);
            return;

        /* ── JIT loop-body batch, item 9a: numeric builtins (float result) ──
           abs(float): val < 0 ? -val : val, so -0.0 and NaN keep their
           bits (unlike a sign-bit mask, which would turn -0.0 into +0.0;
           the VM's comparison leaves both unchanged).  sqrt: compare with
           0; NaN is unordered (jp → ok, since NaN < 0 is false), a value
           strictly below zero (including -inf) jumps to the cold block that
           formats "got %g" from the value in xmm0, otherwise sqrtsd (SSE2,
           correctly rounded, same result as libm sqrt).  pow: evaluate base
           then exponent (left to right, so an error in the base fires
           first), pass base in xmm0 / exponent in xmm1 to libm pow. */
        case JOP_BUILTIN: {
            if (op->subop == JBI_LIST_AT) {
                gen_list_at(g, i, 1);
                return;
            }
            if (op->subop == JBI_ABS) {
                gen_float(g, op->a);
                int ok = jit_label_new(&g->e);
                if (ok < 0) { g->failed = 1; return; }
                jit_emit_xorpd(&g->e, JIT_XMM1, JIT_XMM1);
                jit_emit_ucomisd(&g->e, JIT_XMM0, JIT_XMM1);
                jit_emit_jcc_label(&g->e, JIT_CC_P, ok);   /* NaN */
                jit_emit_jcc_label(&g->e, JIT_CC_AE, ok);  /* >= 0 (incl -0.0) */
                jit_emit_movq_gpr_xmm(&g->e, JIT_RAX, JIT_XMM0);
                jit_emit_mov_imm64(&g->e, JIT_RCX, 0x8000000000000000ULL);
                jit_emit_xor_rr(&g->e, JIT_RAX, JIT_RCX);
                jit_emit_movq_xmm_gpr(&g->e, JIT_XMM0, JIT_RAX);
                jit_label_bind(&g->e, ok);
                return;
            }
            if (op->subop == JBI_SQRT) {
                gen_arg_double(g, op->a);
                int neg = dyn_fail_label(g, op->line, op->col, 0);
                int ok = jit_label_new(&g->e);
                if (ok < 0 || neg < 0 || g->failed) { g->failed = 1; return; }
                jit_emit_xorpd(&g->e, JIT_XMM1, JIT_XMM1);
                jit_emit_ucomisd(&g->e, JIT_XMM0, JIT_XMM1);
                jit_emit_jcc_label(&g->e, JIT_CC_P, ok);   /* NaN: keep */
                jit_emit_jcc_label(&g->e, JIT_CC_B, neg);  /* < 0: VM error */
                jit_label_bind(&g->e, ok);
                jit_emit_sqrtsd(&g->e, JIT_XMM0, JIT_XMM0);
                return;
            }
            /* A7: num.log(x): libm log, with the VM's domain error for
               x <= 0 (and NaN: ucomisd sets CF=ZF=1, caught by jbe) in a
               dynamic cold block that formats "got %g" from xmm0. */
            if (op->subop == JBI_LOG) {
                gen_arg_double(g, op->a);
                int bad = dyn_fail_label(g, op->line, op->col, 1);
                if (bad < 0 || g->failed) { g->failed = 1; return; }
                jit_emit_xorpd(&g->e, JIT_XMM1, JIT_XMM1);
                jit_emit_ucomisd(&g->e, JIT_XMM0, JIT_XMM1);
                jit_emit_jcc_label(&g->e, JIT_CC_BE, bad); /* <= 0 or NaN */
                emit_preserved_call(g, (void *)(uintptr_t)log);
                return;
            }
            /* A7: num.exp(x) — libm exp. */
            if (op->subop == JBI_EXP) {
                gen_arg_double(g, op->a);
                emit_preserved_call(g, (void *)(uintptr_t)exp);
                return;
            }
            /* A7: num.tanh(x) — libm tanh. */
            if (op->subop == JBI_TANH) {
                gen_arg_double(g, op->a);
                emit_preserved_call(g, (void *)(uintptr_t)tanh);
                return;
            }
            /* A7: num.sigmoid(x) = 1.0 / (1.0 + exp(-x)), the VM's exact
               expression (two roundings: exp, add, divide). */
            if (op->subop == JBI_SIGMOID) {
                gen_arg_double(g, op->a);
                jit_emit_mov_imm64(&g->e, JIT_RAX, 0x8000000000000000ULL);
                jit_emit_movq_xmm_gpr(&g->e, JIT_XMM1, JIT_RAX);
                jit_emit_xorpd(&g->e, JIT_XMM0, JIT_XMM1);     /* -x */
                emit_preserved_call(g, (void *)(uintptr_t)exp);
                jit_emit_mov_imm64(&g->e, JIT_RAX, 0x3FF0000000000000ULL);
                jit_emit_movq_xmm_gpr(&g->e, JIT_XMM1, JIT_RAX);  /* 1.0 */
                jit_emit_addsd(&g->e, JIT_XMM1, JIT_XMM0);     /* 1.0 + exp(-x) */
                jit_emit_mov_imm64(&g->e, JIT_RAX, 0x3FF0000000000000ULL);
                jit_emit_movq_xmm_gpr(&g->e, JIT_XMM0, JIT_RAX);  /* 1.0 */
                jit_emit_divsd(&g->e, JIT_XMM0, JIT_XMM1);
                return;
            }
            /* A7: num.relu(x) = x > 0.0 ? x : 0.0; NaN and <= 0 give 0.0. */
            if (op->subop == JBI_RELU) {
                gen_arg_double(g, op->a);
                int zero = jit_label_new(&g->e);
                int done = jit_label_new(&g->e);
                if (zero < 0 || done < 0) { g->failed = 1; return; }
                jit_emit_xorpd(&g->e, JIT_XMM1, JIT_XMM1);
                jit_emit_ucomisd(&g->e, JIT_XMM0, JIT_XMM1);
                jit_emit_jcc_label(&g->e, JIT_CC_BE, zero);  /* <= 0 or NaN */
                jit_emit_jmp_label(&g->e, done);
                jit_label_bind(&g->e, zero);
                jit_emit_xorpd(&g->e, JIT_XMM0, JIT_XMM0);
                jit_label_bind(&g->e, done);
                return;
            }
            if (op->subop == JBI_POW) {
                gen_arg_double(g, op->a);
                jit_emit_movq_gpr_xmm(&g->e, JIT_RAX, JIT_XMM0);
                jit_emit_push_r(&g->e, JIT_RAX);
                jit_emit_push_r(&g->e, JIT_RAX);
                gen_arg_double(g, op->b);
                jit_emit_movq_gpr_xmm(&g->e, JIT_RAX, JIT_XMM0);
                jit_emit_movq_xmm_gpr(&g->e, JIT_XMM1, JIT_RAX);
                jit_emit_pop_r(&g->e, JIT_RCX);
                jit_emit_pop_r(&g->e, JIT_RAX);
                jit_emit_movq_xmm_gpr(&g->e, JIT_XMM0, JIT_RAX);
                emit_preserved_call(g, (void *)(uintptr_t)pow);
                return;
            }
            g->failed = 1;
            return;
        }

        case JOP_UNARY: {
            gen_float(g, op->a);
            /* Flip the sign bit. */
            jit_emit_mov_imm64(&g->e, JIT_RAX, 0x8000000000000000ULL);
            jit_emit_movq_xmm_gpr(&g->e, JIT_XMM1, JIT_RAX);
            jit_emit_xorpd(&g->e, JIT_XMM0, JIT_XMM1);
            return;
        }

        case JOP_ARITH: {
            /* Both operands are evaluated as doubles.  Fast paths avoid the
               machine-stack spill of L when the left operand is a pure leaf
               (evaluate R first, then combine with L from its xmm hot-local
               register, frame slot or literal), or when only R is a leaf
               (evaluate L into xmm0 and load R straight into xmm1).  A leaf
               cannot raise or have side effects, so evaluating it after the
               other operand preserves left-to-right error order.  Everything
               else keeps the historical stack path below. */
            int L = op->a, R = op->b;
            int lleaf = float_leaf_ok(g, L);
            int rleaf = float_leaf_ok(g, R);
            int is_comm = (op->subop == JAR_ADD || op->subop == JAR_MUL);
            /* Both operands are leaves: leaves cannot raise or have side
               effects, so pick the shortest form.  With a direct operand
               form for R this is just "load L into xmm0; op xmm0, R"
               (one movsd + one arithmetic op).  SUB keeps L first; ADD/MUL
               may swap when only R has a direct form. */
            if (op->subop != JAR_DIV && lleaf && rleaf) {
                FloatLeafOp lo = float_leaf_op(g, L);
                FloatLeafOp ro = float_leaf_op(g, R);
                if (is_comm && lo.kind == 0 && ro.kind != 0) {
                    FloatLeafOp tmp = lo; lo = ro; ro = tmp;
                    int ti = L; L = R; R = ti;
                }
                emit_load_float_leafop(g, L, lo, JIT_XMM0);
                if (ro.kind != 0) {
                    emit_sd_leafop(g, op->subop, JIT_XMM0, ro);
                } else {
                    emit_load_float_leafop(g, R, ro, JIT_XMM1);
                    emit_sd_op_reg(g, op->subop, JIT_XMM0, JIT_XMM1);
                }
                return;
            }
            if (lleaf) {
                gen_expr(g, R, 1);                      /* xmm0 = R */
                FloatLeafOp lo = float_leaf_op(g, L);
                if (is_comm) {
                    if (lo.kind != 0) {                 /* xmm0 op= L directly */
                        emit_sd_leafop(g, op->subop, JIT_XMM0, lo);
                        return;
                    }
                    emit_load_float_leafop(g, L, lo, JIT_XMM1); /* xmm1 = L */
                    emit_sd_op_reg(g, op->subop, JIT_XMM0, JIT_XMM1);
                    return;
                }
                jit_emit_movsd_xmm_xmm(&g->e, JIT_XMM1, JIT_XMM0); /* xmm1 = R */
                emit_load_float_leafop(g, L, lo, JIT_XMM0);        /* xmm0 = L */
            } else if (rleaf) {
                gen_expr(g, L, 1);                      /* xmm0 = L */
                if (op->subop != JAR_DIV) {             /* DIV keeps xmm1 for the 0 check */
                    FloatLeafOp ro = float_leaf_op(g, R);
                    if (ro.kind != 0) {                 /* xmm0 op= R directly */
                        emit_sd_leafop(g, op->subop, JIT_XMM0, ro);
                        return;
                    }
                }
                emit_load_float_leaf(g, R, JIT_XMM1);   /* xmm1 = R */
            } else {
                gen_expr(g, op->a, 1);                  /* xmm0 = L */
                jit_emit_sub_rsp(&g->e, 16);
                jit_emit_movsd_store_rsp(&g->e, JIT_XMM0);  /* [rsp] = L */
                gen_expr(g, op->b, 1);                  /* xmm0 = R */
                jit_emit_movsd_xmm_xmm(&g->e, JIT_XMM1, JIT_XMM0);  /* xmm1 = R */
                jit_emit_movsd_load_rsp(&g->e, JIT_XMM0);   /* xmm0 = L */
                jit_emit_add_rsp(&g->e, 16);
            }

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
        case JCM_EQ: case JCM_CASE: return JIT_CC_E;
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
    if (cmp == JCM_EQ || cmp == JCM_NE || cmp == JCM_CASE) {
        jit_emit_cmp_imm8(&g->e, JIT_RDX, 0);
        jit_emit_setcc(&g->e, (cmp == JCM_EQ || cmp == JCM_CASE) ? JIT_CC_E
                                                                 : JIT_CC_NE,
                       JIT_RAX);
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

/* Load an int leaf into dst (rax in the compare paths). */
static void emit_load_int_leafop(MathGen *g, IntLeafOp o, JitReg dst) {
    if (o.kind == 1)      jit_emit_mov_rr(&g->e, dst, (JitReg)o.reg);
    else if (o.kind == 2) jit_emit_load_r_off(&g->e, dst, JIT_RDI, o.off);
    else if (o.kind == 3) jit_emit_mov_imm64(&g->e, dst, (uint64_t)(int64_t)o.imm);
}

/* Load a float leaf into xmm without using rax (rax may hold the int
   operand of a mixed comparison).  Off-shelf literals go through rcx. */
static void emit_load_float_leaf_norax(MathGen *g, int i, JitXmm xmm) {
    const JitOp *op = &g->site->ops[i];
    if (op->family == JOP_LIT) {
        int off = fconst_off(g, op->a);
        if (off >= 0) {
            jit_emit_movsd_load_off(&g->e, xmm, JIT_RDI, off);
            return;
        }
        uint64_t bits = g->site->consts[op->a];
        jit_emit_mov_imm64(&g->e, JIT_RCX, bits);
        jit_emit_movq_xmm_gpr(&g->e, xmm, JIT_RCX);
        return;
    }
    int pi = var_slot(g, op->a);
    int xr = fvar_reg(g, op->a);
    if (xr >= 0) jit_emit_movsd_xmm_xmm(&g->e, xmm, (JitXmm)xr);
    else         jit_emit_movsd_load_off(&g->e, xmm, JIT_RDI, 8 * pi);
}

/* Mixed int/float comparison: rax = int i, xmm0 = double d; result 0/1 bool
   in rax for comparison `cmp` (swapped = 1: the pair is (right int, left
   float), so the ordering flips while unordered stays unordered).  When
   |i| <= 2^53 the int converts to double exactly, so cvtsi2sd + ucomisd
   decides the ordering exactly — infinities compare by category on their
   own, and NaN is excluded through the parity flag like == / != over two
   floats.  Larger magnitudes keep the exact category compare below. */
static void emit_cmp_int_double_bool(MathGen *g, uint8_t cmp, int swapped) {
    int l_slow = jit_label_new(&g->e);
    int l_done = jit_label_new(&g->e);
    if (l_slow < 0 || l_done < 0) { g->failed = 1; return; }

    /* i in [-2^53, 2^53]  <=>  (uint64)(i + 2^53) <= 2^54 */
    jit_emit_mov_rr(&g->e, JIT_RCX, JIT_RAX);
    jit_emit_mov_imm64(&g->e, JIT_RDX, 0x0020000000000000ULL);
    jit_emit_add_rr(&g->e, JIT_RCX, JIT_RDX);
    jit_emit_mov_imm64(&g->e, JIT_RDX, 0x0040000000000000ULL);
    jit_emit_cmp_rr(&g->e, JIT_RCX, JIT_RDX);
    jit_emit_jcc_label(&g->e, JIT_CC_A, l_slow);

    jit_emit_cvtsi2sd(&g->e, JIT_XMM1, JIT_RAX);
    jit_emit_ucomisd(&g->e, JIT_XMM1, JIT_XMM0);
    if (g->failed || g->e.overflow) return;

    /* ucomisd xmm1, xmm0 sets CF=1 for di < d and PF=1 for unordered. */
    uint8_t eff = cmp;
    if (swapped) {
        if (eff == JCM_LT) eff = JCM_GT;
        else if (eff == JCM_GT) eff = JCM_LT;
        else if (eff == JCM_LE) eff = JCM_GE;
        else if (eff == JCM_GE) eff = JCM_LE;
    }
    if (eff == JCM_EQ || eff == JCM_CASE) {
        jit_emit_setcc(&g->e, JIT_CC_E, JIT_RAX);
        jit_emit_setcc(&g->e, JIT_CC_NP, JIT_RCX);
        emit_bool_and(g);
    } else if (eff == JCM_NE) {
        jit_emit_setcc(&g->e, JIT_CC_NE, JIT_RAX);
        jit_emit_setcc(&g->e, JIT_CC_P, JIT_RCX);
        emit_bool_or(g);
    } else if (eff == JCM_LT) {
        jit_emit_setcc(&g->e, JIT_CC_B, JIT_RAX);
        jit_emit_setcc(&g->e, JIT_CC_NP, JIT_RCX);
        emit_bool_and(g);
    } else if (eff == JCM_LE) {
        jit_emit_setcc(&g->e, JIT_CC_BE, JIT_RAX);
        jit_emit_setcc(&g->e, JIT_CC_NP, JIT_RCX);
        emit_bool_and(g);
    } else if (eff == JCM_GT) {        /* CF=0 && ZF=0 excludes unordered */
        jit_emit_setcc(&g->e, JIT_CC_A, JIT_RAX);
        jit_emit_movzx_r8(&g->e, JIT_RAX, JIT_RAX);
    } else {                           /* GE: CF=0 excludes unordered */
        jit_emit_setcc(&g->e, JIT_CC_AE, JIT_RAX);
        jit_emit_movzx_r8(&g->e, JIT_RAX, JIT_RAX);
    }
    jit_emit_jmp_label(&g->e, l_done);

    jit_label_bind(&g->e, l_slow);
    gen_cmp_int_double(g);
    emit_cat_bool(g, cmp, swapped);

    jit_label_bind(&g->e, l_done);
}

/* Evaluate floats L and R and leave the ucomisd flags for (L vs R).
   When R is a pure leaf with a direct operand form (hot-local register,
   shelf literal or frame slot) the left value stays in xmm0 and R is read
   straight from its register or memory slot, with no machine-stack spill.
   R is a side-effect-free leaf, so evaluating it after L keeps the VM's
   left-to-right order for anything that can raise. */
static void emit_cmp_ff(MathGen *g, int L, int R) {
    if (float_leaf_ok(g, R)) {
        FloatLeafOp ro = float_leaf_op(g, R);
        if (ro.kind == 1) {
            gen_float(g, L);
            if (g->failed || g->e.overflow) return;
            jit_emit_ucomisd(&g->e, JIT_XMM0, (JitXmm)ro.reg);
            return;
        }
        if (ro.kind == 2) {
            gen_float(g, L);
            if (g->failed || g->e.overflow) return;
            jit_emit_movsd_load_off(&g->e, JIT_XMM1, JIT_RDI, ro.off);
            jit_emit_ucomisd(&g->e, JIT_XMM0, JIT_XMM1);
            return;
        }
    }
    gen_float(g, L);                          /* xmm0 = L */
    jit_emit_sub_rsp(&g->e, 16);
    jit_emit_movsd_store_rsp(&g->e, JIT_XMM0);
    gen_float(g, R);                          /* xmm0 = R */
    jit_emit_movsd_xmm_xmm(&g->e, JIT_XMM1, JIT_XMM0);
    jit_emit_movsd_load_rsp(&g->e, JIT_XMM0);
    jit_emit_add_rsp(&g->e, 16);
    jit_emit_ucomisd(&g->e, JIT_XMM0, JIT_XMM1);
}

/* Evaluate ints L and R and leave the cmp flags for (L - R).  When R is a
   pure leaf with a direct operand form (hot-local register, frame slot or
   signed imm32 literal) it is applied straight off L with no machine-stack
   push/pop; L is used from its hot-local register directly when it has
   one.  Leaves cannot raise or have side effects, so evaluating L first and
   reading R after preserves the VM's left-to-right order. */
static void emit_cmp_ii(MathGen *g, int L, int R) {
    IntLeafOp ro = int_leaf_op(g, R);
    if (ro.kind != 0) {
        IntLeafOp lo = int_leaf_op(g, L);
        JitReg lreg;
        if (lo.kind == 1) {
            lreg = (JitReg)lo.reg;
        } else {
            gen_int(g, L);
            if (g->failed || g->e.overflow) return;
            lreg = JIT_RAX;
        }
        if (ro.kind == 3)
            jit_emit_cmp_imm32(&g->e, lreg, ro.imm);
        else if (ro.kind == 1)
            jit_emit_cmp_rr(&g->e, lreg, (JitReg)ro.reg);
        else
            jit_emit_cmp_r_mem(&g->e, lreg, JIT_RDI, ro.off);
        return;
    }
    gen_int(g, L);
    jit_emit_push_r(&g->e, JIT_RAX);
    gen_int(g, R);
    jit_emit_mov_rr(&g->e, JIT_RCX, JIT_RAX);
    jit_emit_pop_r(&g->e, JIT_RAX);
    jit_emit_cmp_rr(&g->e, JIT_RAX, JIT_RCX);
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

    /* Gate 4: == / != over str/none operands.  A NULL pointer is none:
       none equals none, none never equals a string, and two strings
       compare byte-for-byte like the VM's strcmp.  Owned operands are
       released after the result is saved. */
    if (variant == JTV_CMP_NN) {
        int ownL = expr_owned_nstr(g, L);
        int ownR = expr_owned_nstr(g, R);
        if (tag_type_of(g, L) == JIT_MATH_NONE) {
            gen_none(g, L);
            jit_emit_xor_rr(&g->e, JIT_RAX, JIT_RAX);
        } else {
            gen_nstr(g, L);
        }
        if (g->failed || g->e.overflow) return;
        if (ownL) {
            if (g->otmp_off < 0) { g->failed = 1; return; }
            jit_emit_store_r_off(&g->e, JIT_RDI, JIT_RAX, g->otmp_off);
        } else {
            jit_emit_push_r(&g->e, JIT_RAX);
        }
        if (tag_type_of(g, R) == JIT_MATH_NONE) {
            gen_none(g, R);
            jit_emit_xor_rr(&g->e, JIT_RAX, JIT_RAX);
        } else {
            gen_nstr(g, R);
        }
        if (g->failed || g->e.overflow) return;
        if (ownR) {
            if (g->otmp2_off < 0) { g->failed = 1; return; }
            jit_emit_store_r_off(&g->e, JIT_RDI, JIT_RAX, g->otmp2_off);
            jit_emit_load_r_off(&g->e, JIT_RCX, JIT_RDI, g->otmp2_off);
        } else {
            jit_emit_mov_rr(&g->e, JIT_RCX, JIT_RAX);
        }
        if (ownL)
            jit_emit_load_r_off(&g->e, JIT_RAX, JIT_RDI, g->otmp_off);
        else
            jit_emit_pop_r(&g->e, JIT_RAX);
        emit_call_cmp_str(g);
        if (g->failed || g->e.overflow) return;
        if (cmp == JCM_NE) {
            jit_emit_test_rr(&g->e, JIT_RAX);
            jit_emit_setcc(&g->e, JIT_CC_E, JIT_RAX);
            jit_emit_movzx_r8(&g->e, JIT_RAX, JIT_RAX);
        }
        if (ownL || ownR) {
            jit_emit_push_r(&g->e, JIT_RAX);
            if (ownR) {
                jit_emit_load_r_off(&g->e, JIT_RAX, JIT_RDI, g->otmp2_off);
                jit_emit_xor_rr(&g->e, JIT_RCX, JIT_RCX);
                jit_emit_store_r_off(&g->e, JIT_RDI, JIT_RCX, g->otmp2_off);
                emit_call_rax_arg(g, (void *)(uintptr_t)bx_str_release);
            }
            if (ownL) {
                jit_emit_load_r_off(&g->e, JIT_RAX, JIT_RDI, g->otmp_off);
                jit_emit_xor_rr(&g->e, JIT_RCX, JIT_RCX);
                jit_emit_store_r_off(&g->e, JIT_RDI, JIT_RCX, g->otmp_off);
                emit_call_rax_arg(g, (void *)(uintptr_t)bx_str_release);
            }
            jit_emit_pop_r(&g->e, JIT_RAX);
        }
        return;
    }

    /* int/float ==/!= none: a native numeric value is never none (the VM:
       `1 == none` false, `1 != none` true).  Evaluate the numeric side (it
       can still deopt, e.g. list.at out of range) and leave the constant
       result 0 or 1 in rax. */
    if (variant == JTV_CMP_NONE_CONST) {
        int num = (tag_type_of(g, L) == JIT_MATH_NONE) ? R : L;
        if (tag_type_of(g, num) == JIT_MATH_FLOAT)
            gen_float(g, num);
        else
            gen_int(g, num);
        if (g->failed || g->e.overflow) return;
        jit_emit_mov_imm64(&g->e, JIT_RAX, (cmp == JCM_NE) ? 1 : 0);
        return;
    }

    if (variant == JTV_CMP_II) {
        emit_cmp_ii(g, L, R);
        if (g->failed || g->e.overflow) return;
        jit_emit_setcc(&g->e, (JitCond)int_cmp_cond(cmp), JIT_RAX);
        jit_emit_movzx_r8(&g->e, JIT_RAX, JIT_RAX);
        return;
    }

    if (variant == JTV_CMP_FF) {
        emit_cmp_ff(g, L, R);
        if (g->failed || g->e.overflow) return;
        /* ucomisd sets PF for unordered (NaN): == must be false, != true,
           and every ordering comparison false.  Unsigned conditions B / A /
           BE / AE already exclude unordered (CF=1 there); AND with NP keeps
           the rule explicit and uniform. */
        if (cmp == JCM_EQ || cmp == JCM_CASE) {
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
        if (float_leaf_ok(g, R)) {
            /* R is a float leaf: evaluate L first (VM order), then read R
               straight into xmm0 without pushing rax. */
            gen_int(g, L);
            if (g->failed || g->e.overflow) return;
            emit_load_float_leaf_norax(g, R, JIT_XMM0);
            emit_cmp_int_double_bool(g, cmp, 0);
            return;
        }
        IntLeafOp lo = int_leaf_op(g, L);
        if (lo.kind != 0) {
            /* L is an int leaf: evaluate R (can raise) first, then read L
               into rax — the leaf has no effects, so error order matches. */
            gen_float(g, R);
            if (g->failed || g->e.overflow) return;
            emit_load_int_leafop(g, lo, JIT_RAX);
            emit_cmp_int_double_bool(g, cmp, 0);
            return;
        }
        gen_int(g, L);
        jit_emit_push_r(&g->e, JIT_RAX);
        gen_float(g, R);
        jit_emit_pop_r(&g->e, JIT_RAX);
        emit_cmp_int_double_bool(g, cmp, 0);
        return;
    }

    /* float vs int: evaluate the float, stash it, evaluate the int into rax
       and reload the float into xmm0.  Leaf operands skip the stack spill. */
    IntLeafOp ro2 = int_leaf_op(g, R);
    if (ro2.kind != 0) {
        gen_float(g, L);
        if (g->failed || g->e.overflow) return;
        emit_load_int_leafop(g, ro2, JIT_RAX);
        emit_cmp_int_double_bool(g, cmp, 1);
        return;
    }
    if (float_leaf_ok(g, L)) {
        gen_int(g, R);
        if (g->failed || g->e.overflow) return;
        emit_load_float_leaf_norax(g, L, JIT_XMM0);
        emit_cmp_int_double_bool(g, cmp, 1);
        return;
    }
    gen_float(g, L);
    jit_emit_sub_rsp(&g->e, 16);
    jit_emit_movsd_store_rsp(&g->e, JIT_XMM0);
    gen_int(g, R);
    jit_emit_movsd_load_rsp(&g->e, JIT_XMM0);
    jit_emit_add_rsp(&g->e, 16);
    emit_cmp_int_double_bool(g, cmp, 1);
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
    } else if (op->family == JOP_BUILTIN) {
        /* Item 9a: an argument itself errors at runtime (e.g. abs(1 / z));
           evaluate the arguments left to right so the argument's own cold
           block fires first, then use the builtin's VM message. */
        gen_expr(g, op->a, 0);
        if (op->subop == JBI_POW) gen_expr(g, op->b, 0);
        switch (op->subop) {
            case JBI_ABS:   msg = "abs() requires int or float"; break;
            case JBI_FLOOR: msg = "num.floor() requires a number"; break;
            case JBI_CEIL:  msg = "num.ceil() requires a number"; break;
            case JBI_SQRT:  msg = "num.sqrt() requires a number"; break;
            case JBI_POW:   msg = "num.pow() requires numbers"; break;
            case JBI_LOG:     msg = "num.log() requires a number"; break;
            case JBI_EXP:     msg = "num.exp() requires a number"; break;
            case JBI_SIGMOID: msg = "num.sigmoid() requires a number"; break;
            case JBI_TANH:    msg = "num.tanh() requires a number"; break;
            case JBI_RELU:    msg = "num.relu() requires a number"; break;
            case JBI_LEN:     msg = "len() requires list or str"; break;
            case JBI_STR_BYTES: msg = "str.bytes() requires a string"; break;
            default:        msg = "num.round() requires a number"; break;
        }
    } else if (op->family == JOP_CALL) {
        /* Item 9b: the type pass never gives a call the ERR variant (an
           erroring argument or return expression declines the loop), so
           this is unreachable; be defensive rather than miscompile. */
        g->failed = 1;
        return;
    } else {
        msg = "type mismatch in binary operation";
    }
    jit_emit_jmp_label(&g->e, fail_label(g, msg, op->line, op->col));
}

/* Leave 0 or 1 in rax: truthiness of `n` (int/float/bool, and A4: a string
   local or a list variable/parameter), like value_truthy. */
static void gen_truthy(MathGen *g, int i) {
    if (g->failed || g->e.overflow) return;
    int nt = tag_type_of(g, i);
    /* ── A4 (item 7): non-numeric truthiness in an `if` condition ──
       A string local carries the value_truthy rule `s && s[0] != '\0'`.
       The only str-typed native value is the catch variable (its slot holds
       the non-null message pointer written by a landing pad, or 0 before
       any error), and it is always a plain JOP_VAR of a local.  The byte
       load reads exactly the first character. */
    /* Gate 4: NSTR truthiness is `s && s[0] != '\0'` (NULL = none is
       false); NONE is always false.  An owned str-returning call releases
       its result after the flag is computed. */
    if (nt == JIT_MATH_NONE) {
        gen_none(g, i);
        jit_emit_xor_rr(&g->e, JIT_RAX, JIT_RAX);
        return;
    }
    if (nt == JIT_MATH_NSTR) {
        int owned = expr_owned_nstr(g, i);
        gen_nstr(g, i);
        if (g->failed || g->e.overflow) return;
        if (owned) {
            emit_call_rax_arg(g, (void *)(uintptr_t)bx_jit_str_truthy_owned);
            return;
        }
        int zero = jit_label_new(&g->e), end = jit_label_new(&g->e);
        if (zero < 0 || end < 0) { g->failed = 1; return; }
        jit_emit_test_rr(&g->e, JIT_RAX);
        jit_emit_jcc_label(&g->e, JIT_CC_E, zero);
        jit_emit_load_u8_off(&g->e, JIT_RCX, JIT_RAX, 0);
        jit_emit_test_rr(&g->e, JIT_RCX);
        jit_emit_setcc(&g->e, JIT_CC_NE, JIT_RAX);
        jit_emit_movzx_r8(&g->e, JIT_RAX, JIT_RAX);
        jit_emit_jmp_label(&g->e, end);
        jit_label_bind(&g->e, zero);
        jit_emit_xor_rr(&g->e, JIT_RAX, JIT_RAX);
        jit_label_bind(&g->e, end);
        return;
    }
    if (nt == JIT_MATH_STR) {
        const JitOp *op = &g->site->ops[i];
        if (op->family != JOP_VAR || !jit_site_var_is_local(g->site, op->a)) {
            g->failed = 1;
            return;
        }
        int pi = var_slot(g, op->a);
        int zero = jit_label_new(&g->e), end = jit_label_new(&g->e);
        if (pi < 0 || zero < 0 || end < 0) { g->failed = 1; return; }
        jit_emit_load_r_off(&g->e, JIT_RAX, JIT_RDI, 8 * pi);   /* char *s     */
        jit_emit_test_rr(&g->e, JIT_RAX);
        jit_emit_jcc_label(&g->e, JIT_CC_E, zero);
        jit_emit_load_u8_off(&g->e, JIT_RCX, JIT_RAX, 0);       /* s[0]        */
        jit_emit_test_rr(&g->e, JIT_RCX);
        jit_emit_setcc(&g->e, JIT_CC_NE, JIT_RAX);
        jit_emit_movzx_r8(&g->e, JIT_RAX, JIT_RAX);
        jit_emit_jmp_label(&g->e, end);
        jit_label_bind(&g->e, zero);
        jit_emit_mov_imm64(&g->e, JIT_RAX, 0);
        jit_label_bind(&g->e, end);
        return;
    }
    /* A list variable (loop sites: rsi slot-pointer array) or list parameter
       (function sites: rdi frame, the slot holds the borrowed BloomValue*)
       is truthy iff len > 0, the value_truthy VAL_LIST rule.  The runner
       only accepts non-empty uniform int/float lists natively, and native
       code cannot mutate a list, so len is constant for the call. */
    if (nt < 0 && (tag_variant_of(g, i) == JTV_LIST_I ||
                   tag_variant_of(g, i) == JTV_LIST_F)) {
        const JitOp *op = &g->site->ops[i];
        if (op->family != JOP_VAR || jit_site_var_is_local(g->site, op->a) ||
            op->a >= (uint16_t)g->param_count ||
            g->params[op->a].list_elem == 0 ||
            (g->site->kind != JIT_SITE_FUNC && g->site->kind != JIT_SITE_LOOP)) {
            g->failed = 1;
            return;
        }
        if (g->site->kind == JIT_SITE_FUNC)
            jit_emit_load_r_off(&g->e, JIT_RCX, JIT_RDI, 8 * op->a);
        else
            jit_emit_load_r_off(&g->e, JIT_RCX, JIT_RSI, 8 * op->a);
        jit_emit_load_r32_off(&g->e, JIT_RAX, JIT_RCX, 16);     /* len (u32)   */
        jit_emit_test_rr(&g->e, JIT_RAX);
        jit_emit_setcc(&g->e, JIT_CC_NE, JIT_RAX);
        jit_emit_movzx_r8(&g->e, JIT_RAX, JIT_RAX);
        return;
    }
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

/* Polish 2: short-circuit `and`/`or`.  Both operands and the result have the
   same type (int, bool or float; checked by the type pass).  Evaluate the
   left operand first; if it decides the result (falsy for `and`, truthy for
   `or`) jump past the right operand and keep the left value in place.
   Otherwise evaluate the right operand; its value is the result.  The left
   value and its truthiness are computed without losing the deciding value:
   int/bool stay in rax across the branch, float stays in xmm0 (gen_truthy
   leaves it there). */
static void gen_logic(MathGen *g, int i) {
    if (g->failed || g->e.overflow) return;
    const JitOp *op = &g->site->ops[i];
    int nt = tag_type_of(g, i);
    int end = jit_label_new(&g->e);
    if (end < 0) { g->failed = 1; return; }
    int cc = (op->subop == JLOG_AND) ? JIT_CC_E : JIT_CC_NE;
    if (nt == JIT_MATH_FLOAT) {
        gen_truthy(g, op->a);            /* rax = truthy(left), xmm0 = left */
        if (g->failed || g->e.overflow) return;
        jit_emit_test_rr(&g->e, JIT_RAX);
        jit_emit_jcc_label(&g->e, (JitCond)cc, end);
        gen_float(g, op->b);
        if (g->failed || g->e.overflow) return;
        jit_label_bind(&g->e, end);
    } else {
        gen_expr(g, op->a, 0);           /* rax = left value */
        if (g->failed || g->e.overflow) return;
        jit_emit_test_rr(&g->e, JIT_RAX);
        jit_emit_jcc_label(&g->e, (JitCond)cc, end);
        gen_expr(g, op->b, 0);           /* rax = right value */
        if (g->failed || g->e.overflow) return;
        jit_label_bind(&g->e, end);
    }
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
        emit_load_var(g, op->a, pi);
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
        jit_emit_setcc(&g->e, (op->subop == JCM_EQ || op->subop == JCM_CASE)
                                  ? JIT_CC_E : JIT_CC_NE, JIT_RAX);
        jit_emit_movzx_r8(&g->e, JIT_RAX, JIT_RAX);
        return;
    }
    if (op->family == JOP_CONV && op->subop == JCV_BOOL) {  /* A7: bool(x) */
        gen_truthy(g, op->a);
        return;
    }
    if (op->family == JOP_CMP) { gen_cmp(g, i); return; }
    if (op->family == JOP_CALL) { gen_call(g, i); return; }  /* item 9b */
    if (op->family == JOP_LOGIC) { gen_logic(g, i); return; } /* Polish 2 */
    g->failed = 1;
}

/* Fused compare-and-branch for a branch/while condition whose root is a
   compare: evaluate the comparison and jump straight to `false_label` when
   the condition is false (falling through when it is true).  This skips
   the setcc/movzx/test/je round trip and is only valid where the bool value
   is consumed by the branch itself (never materialized).  Returns 1 when it
   emitted the branch, 0 when the caller must fall back to gen_truthy.
   NaN rules are identical to gen_cmp: unordered makes ==, <, >, <=, >=
   false and != true. */
static int gen_branch_false(MathGen *g, int i, int false_label) {
    if (g->failed || g->e.overflow) return 1;
    if (i < 0 || i >= g->site->op_count) return 0;
    if (tag_type_of(g, i) != JIT_MATH_BOOL) return 0;
    const JitOp *op = &g->site->ops[i];
    if (op->family != JOP_CMP) return 0;
    uint8_t cmp = op->subop;
    uint8_t variant = tag_variant_of(g, i);
    int L = op->a, R = op->b;

    if (variant == JTV_CMP_II) {
        emit_cmp_ii(g, L, R);
        if (g->failed || g->e.overflow) return 1;
        JitCond inv;
        switch (int_cmp_cond(cmp)) {
            case JIT_CC_E:  inv = JIT_CC_NE; break;
            case JIT_CC_NE: inv = JIT_CC_E;  break;
            case JIT_CC_L:  inv = JIT_CC_GE; break;
            case JIT_CC_GE: inv = JIT_CC_L;  break;
            case JIT_CC_LE: inv = JIT_CC_G;  break;
            default:        inv = JIT_CC_LE; break;   /* G */
        }
        jit_emit_jcc_label(&g->e, inv, false_label);
        return 1;
    }
    if (variant == JTV_CMP_BB) {
        gen_bool(g, L);
        jit_emit_push_r(&g->e, JIT_RAX);
        gen_bool(g, R);
        jit_emit_mov_rr(&g->e, JIT_RCX, JIT_RAX);
        jit_emit_pop_r(&g->e, JIT_RAX);
        jit_emit_cmp_rr(&g->e, JIT_RAX, JIT_RCX);
        jit_emit_jcc_label(&g->e,
                           (cmp == JCM_EQ || cmp == JCM_CASE) ? JIT_CC_NE : JIT_CC_E,
                           false_label);
        return 1;
    }
    if (variant == JTV_CMP_FF) {
        emit_cmp_ff(g, L, R);
        if (g->failed || g->e.overflow) return 1;
        /* ucomisd unordered (NaN) sets ZF=PF=CF=1 and the unsigned
           conditions B / BE are true, A / AE false. */
        if (cmp == JCM_EQ || cmp == JCM_CASE) {
            jit_emit_jcc_label(&g->e, JIT_CC_NE, false_label);
            jit_emit_jcc_label(&g->e, JIT_CC_P, false_label);
        } else if (cmp == JCM_NE) {
            int done = jit_label_new(&g->e);
            if (done < 0) { g->failed = 1; return 1; }
            jit_emit_jcc_label(&g->e, JIT_CC_P, done);   /* unordered: != is true */
            jit_emit_jcc_label(&g->e, JIT_CC_E, false_label);
            jit_label_bind(&g->e, done);
        } else if (cmp == JCM_LT) {
            jit_emit_jcc_label(&g->e, JIT_CC_AE, false_label);
            jit_emit_jcc_label(&g->e, JIT_CC_P, false_label);
        } else if (cmp == JCM_GT) {
            jit_emit_jcc_label(&g->e, JIT_CC_BE, false_label); /* also unordered */
        } else if (cmp == JCM_LE) {
            jit_emit_jcc_label(&g->e, JIT_CC_A, false_label);
            jit_emit_jcc_label(&g->e, JIT_CC_P, false_label);
        } else {                                         /* GE */
            jit_emit_jcc_label(&g->e, JIT_CC_B, false_label);  /* also unordered */
        }
        return 1;
    }
    /* int-vs-float compares (and anything else) keep the materialized path. */
    return 0;
}

/* str(x) of a number: formats with value_to_str(), the exact function the
   VM's OP_STR_CONV uses, and returns a bx_ block (released with bx_free() by
   the caller after val_str() copies it). */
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
    int is_float = (tag_type_of(g, arg) == JIT_MATH_FLOAT);
    if (is_float) gen_float(g, arg);
    else          gen_int(g, arg);
    /* bx_jit_num_to_str calls value_to_str (printf-family) and takes the
       value bits in rdi plus the float flag in rsi.  The generated code
       needs the ABI here: rsp 16-byte aligned at the call, and the frame
       base (rdi) / env slots (rsi) preserved for the rest of the
       expression.  Spill the float hot locals and push the real rdi/rsi
       before overwriting them with the call arguments — emit_preserved_call
       cannot be used because it saves whatever is in rdi/rsi at that point. */
    emit_spill_fregs(g, JIT_RDI);
    jit_emit_push_r(&g->e, JIT_RDI);
    jit_emit_push_r(&g->e, JIT_RSI);
    if (is_float) {
        jit_emit_movq_gpr_xmm(&g->e, JIT_RDI, JIT_XMM0);
        jit_emit_mov_imm64(&g->e, JIT_RSI, 1);
    } else {
        jit_emit_mov_rr(&g->e, JIT_RDI, JIT_RAX);
        jit_emit_mov_imm64(&g->e, JIT_RSI, 0);
    }
    jit_emit_store_rbp_disp8(&g->e, JIT_RSP, -8);
    jit_emit_and_rsp_imm8(&g->e, 0xF0);
    jit_emit_call_abs(&g->e, (void *)(uintptr_t)bx_jit_num_to_str);
    jit_emit_load_rbp_disp8(&g->e, JIT_RSP, -8);
    jit_emit_pop_r(&g->e, JIT_RSI);
    jit_emit_pop_r(&g->e, JIT_RDI);
    emit_reload_fregs(g, JIT_RDI);
}

/* Gate 4: a str-returning foreign call produces an owned, refcounted
   char* (NULL = none); literals are interned and variables/parameters are
   borrowed.  P3: a string concat (`str + str`, JOP_ARITH/JAR_ADD typed
   NSTR) also produces an owned, refcounted char* (never NULL).  These are
   the only owned NSTR expression results. */
static int expr_owned_nstr(const MathGen *g, int i) {
    if (i < 0 || i >= g->site->op_count) return 0;
    if (tag_type_of(g, i) != JIT_MATH_NSTR) return 0;
    const JitOp *op = &g->site->ops[i];
    if (op->family == JOP_ARITH && op->subop == JAR_ADD) return 1;
    if (op->family == JOP_BUILTIN && op->subop == JBI_STR_FROM) return 1;
    if (op->family != JOP_CALL) return 0;
    if (op->a >= g->site->call_count) return 0;
    const JitCall *call = &g->site->calls[op->a];
    return call->state == JIT_CALL_FOREIGN && call->ffi_ret_type == FFI_STR;
}

/* Evaluate a native str node; result is the char* pointer in rax (NULL
   stands for none at run time). */
static void gen_nstr(MathGen *g, int i) {
    if (g->failed || g->e.overflow) return;
    const JitOp *op = &g->site->ops[i];
    if (op->family == JOP_LIT && op->subop == JLIT_STR) {
        if (op->a >= g->site->str_count) { g->failed = 1; return; }
        jit_emit_mov_imm64(&g->e, JIT_RAX,
                           (uint64_t)(uintptr_t)g->site->strs[op->a]);
        return;
    }
    if (op->family == JOP_VAR) {
        int pi = var_slot(g, op->a);
        if (pi < 0) { g->failed = 1; return; }
        jit_emit_load_r_off(&g->e, JIT_RAX, JIT_RDI, 8 * pi);
        return;
    }
    if (op->family == JOP_CALL) { gen_call(g, i); return; }
    if (op->family == JOP_ARITH) {
        /* P3: `str + str` (typecheck guarantees JAR_ADD, both operands
           typed NSTR and borrowed: a string literal or a variable).  Both
           operands are evaluated before the operation, then a NULL (none)
           operand raises the VM's type message at the `+` position.  The
           result in rax is a new owned string (never NULL). */
        int L = op->a, R = op->b;
        const JitOp *lo = (L >= 0 && L < g->site->op_count) ? &g->site->ops[L] : NULL;
        const JitOp *ro = (R >= 0 && R < g->site->op_count) ? &g->site->ops[R] : NULL;
        int lb = lo && (lo->family == JOP_VAR ||
                        (lo->family == JOP_LIT && lo->subop == JLIT_STR));
        int rb = ro && (ro->family == JOP_VAR ||
                        (ro->family == JOP_LIT && ro->subop == JLIT_STR));
        if (op->subop != JAR_ADD || !lb || !rb) { g->failed = 1; return; }
        gen_nstr(g, L);
        if (g->failed || g->e.overflow) return;
        jit_emit_push_r(&g->e, JIT_RAX);
        gen_nstr(g, R);
        if (g->failed || g->e.overflow) return;
        jit_emit_mov_rr(&g->e, JIT_RCX, JIT_RAX);
        jit_emit_pop_r(&g->e, JIT_RAX);
        int bad = fail_label(g, "type mismatch in binary operation",
                             op->line, op->col);
        if (g->failed || g->e.overflow) return;
        jit_emit_test_rr(&g->e, JIT_RAX);
        jit_emit_jcc_label(&g->e, JIT_CC_E, bad);
        jit_emit_test_rr(&g->e, JIT_RCX);
        jit_emit_jcc_label(&g->e, JIT_CC_E, bad);
        emit_call_str_concat(g);
        return;
    }
    if (op->family == JOP_BUILTIN && op->subop == JBI_STR_FROM) {
        /* P3 S4: str.from(x) — evaluate the int/float/bool argument, then
           format it (value_to_str) into a new owned, refcounted string. */
        int at = tag_type_of(g, op->a);
        if (at == JIT_MATH_FLOAT) {
            gen_float(g, op->a);
            if (g->failed || g->e.overflow) return;
            jit_emit_movq_gpr_xmm(&g->e, JIT_RAX, JIT_XMM0);
            emit_call_rax_arg(g, (void *)(uintptr_t)bx_jit_str_from_float_bits);
        } else if (at == JIT_MATH_BOOL) {
            gen_bool(g, op->a);
            if (g->failed || g->e.overflow) return;
            emit_call_rax_arg(g, (void *)(uintptr_t)bx_jit_str_from_bool);
        } else if (at == JIT_MATH_INT) {
            gen_int(g, op->a);
            if (g->failed || g->e.overflow) return;
            emit_call_rax_arg(g, (void *)(uintptr_t)bx_jit_str_from_int);
        } else {
            g->failed = 1;
        }
        return;
    }
    g->failed = 1;
}

/* Evaluate a native none node for its side effects / errors; no value. */
static void gen_none(MathGen *g, int i) {
    if (g->failed || g->e.overflow) return;
    const JitOp *op = &g->site->ops[i];
    if (op->family == JOP_LIT && op->subop == JLIT_NONE) return;
    if (op->family == JOP_VAR) return;
    if (op->family == JOP_CALL) { gen_call(g, i); return; }
    g->failed = 1;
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
    } else if (nt == JIT_MATH_NSTR) {
        gen_nstr(g, i);
    } else if (nt == JIT_MATH_NONE) {
        gen_none(g, i);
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
    g.fst_slot = -1;
    g.site = site;
    g.tags = tags;
    g.params = params;
    g.param_count = param_count;
    g.loop_top = -1;
    g.loop_done = -1;
    g.deopt_label = -1;
    g.exit_label = -1;
    g.inline_ret_label = -1;
    g.func_ret_label = -1;
    g.ret_slot = -1;
    g.slots_slot = -1;
    g.ctx_slot = -1;
    g.otmp_off = -1;
    g.otmp2_off = -1;
    alloc_local_regs(&g);
    jit_emit_init(&g.e, buf);

    /* Prologue: save rbx/rbp (callee-saved); rbx keeps the error slot, rbp the
       frame base for the error blocks. */
    jit_emit_push_r(&g.e, JIT_RBX);
    jit_emit_push_r(&g.e, JIT_RBP);
    jit_emit_mov_rr(&g.e, JIT_RBX, JIT_RDX);
    jit_emit_mov_rr(&g.e, JIT_RBP, JIT_RSP);
    /* Save the out pointer: a str() conversion calls a C helper, which
       clobbers rsi (as well as rdi/rdx/rax and the flag registers).  The
       frame reserves two slots below rbp: [rbp-8] is the scratch slot
       emit_preserved_call saves rsp in, and [rbp-16] holds the out pointer
       (the remaining 8 bytes keep rsp 16-byte aligned).  A `push rsi`
       would put the out pointer in [rbp-8] and every preserved C call would
       overwrite it. */
    jit_emit_sub_rsp(&g.e, 24);
    jit_emit_store_rbp_disp8(&g.e, JIT_RSI, -16);

    gen_expr(&g, site->root, rt == JIT_MATH_FLOAT);

    if (!g.failed && !g.e.overflow) {
        /* Success path: *out = result, return 0. */
        if (rt == JIT_MATH_FLOAT) {
            jit_emit_movq_gpr_xmm(&g.e, JIT_RAX, JIT_XMM0);
        }
        jit_emit_load_rbp_disp8(&g.e, JIT_RCX, -16);  /* saved out pointer */
        jit_emit_store_r(&g.e, JIT_RCX, JIT_RAX);
        jit_emit_xor_rr(&g.e, JIT_RAX, JIT_RAX);
        jit_emit_mov_rr(&g.e, JIT_RSP, JIT_RBP);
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
            jit_site_var_is_captured(g->site, pi)) {
            g->failed = 1;
            return;
        }
        int rhs = op->b;
        if (vt == JIT_MATH_NSTR) {
            /* Gate 4 (Q2): assignment to a loop-local NSTR slot.  The slot
               owns a reference: a borrowed RHS is retained, an owned
               str-returning call transfers its reference, and the previous
               slot value is released after the new one is stored. */
            if ((g->site->kind != JIT_SITE_LOOP &&
                 g->site->kind != JIT_SITE_FUNC) ||
                !jit_site_var_is_local(g->site, pi) ||
                tag_type_of(g, rhs) != JIT_MATH_NSTR) {
                g->failed = 1;
                return;
            }
            /* P3: `s = s + tail` (the assigned local is the concat's left
               operand).  The VM compiles this shape to OP_APPEND, which
               grows s's buffer in place when it is uniquely referenced
               (O(n) for a loop of appends); do the same natively so string
               building does not do a fresh concat copy per iteration
               (O(n^2)).  When the in-place append declines (buffer shared,
               growth refused) the normal fresh concat below runs and
               releases the old value, giving the VM's exact result. */
            if (rhs < g->site->op_count &&
                g->site->ops[rhs].family == JOP_ARITH &&
                g->site->ops[rhs].subop == JAR_ADD &&
                g->site->ops[rhs].a < g->site->op_count &&
                g->site->ops[g->site->ops[rhs].a].family == JOP_VAR &&
                (int)g->site->ops[g->site->ops[rhs].a].a == pi &&
                /* `s = s + s`: the tail aliases the buffer being grown, so
                   an in-place append would read freed memory after realloc
                   (the VM's OP_APPEND also declines it: refs != 2).  Keep
                   the fresh-concat path for it. */
                !(g->site->ops[rhs].b < g->site->op_count &&
                  g->site->ops[g->site->ops[rhs].b].family == JOP_VAR &&
                  (int)g->site->ops[g->site->ops[rhs].b].a == pi)) {
                const JitOp *cop = &g->site->ops[rhs];
                gen_nstr(g, cop->b);
                if (g->failed || g->e.overflow) return;
                int bad = fail_label(g, "type mismatch in binary operation",
                                     cop->line, cop->col);
                if (g->failed || g->e.overflow) return;
                jit_emit_test_rr(&g->e, JIT_RAX);
                jit_emit_jcc_label(&g->e, JIT_CC_E, bad);
                jit_emit_mov_rr(&g->e, JIT_RCX, JIT_RAX); /* arg2: tail */
                jit_emit_push_r(&g->e, JIT_RCX);          /* tail across call */
                /* arg1: &slot = frame base (rdi) + 8*pi */
                jit_emit_mov_rr(&g->e, JIT_RAX, JIT_RDI);
                jit_emit_add_imm32(&g->e, JIT_RAX, 8 * pi);
                emit_call_str_append(g);
                if (g->failed || g->e.overflow) return;
                jit_emit_pop_r(&g->e, JIT_RCX);    /* tail */
                int done = jit_label_new(&g->e);
                if (done < 0) { g->failed = 1; return; }
                jit_emit_test_rr(&g->e, JIT_RAX);
                jit_emit_jcc_label(&g->e, JIT_CC_NE, done);
                /* Fallback: fresh concat of the current slot value and tail. */
                jit_emit_load_r_off(&g->e, JIT_RAX, JIT_RDI, 8 * pi);
                jit_emit_test_rr(&g->e, JIT_RAX);
                jit_emit_jcc_label(&g->e, JIT_CC_E, bad);
                emit_call_str_concat(g);
                if (g->failed || g->e.overflow) return;
                jit_emit_load_r_off(&g->e, JIT_RCX, JIT_RDI, 8 * pi);
                jit_emit_store_r_off(&g->e, JIT_RDI, JIT_RAX, 8 * pi);
                jit_emit_mov_rr(&g->e, JIT_RAX, JIT_RCX);
                emit_call_rax_arg(g, (void *)(uintptr_t)bx_str_release);
                jit_label_bind(&g->e, done);
                return;
            }
            int owned = expr_owned_nstr(g, rhs);
            gen_nstr(g, rhs);
            if (g->failed || g->e.overflow) return;
            if (!owned) {
                jit_emit_push_r(&g->e, JIT_RAX);
                emit_call_rax_arg(g, (void *)(uintptr_t)bx_str_retain);
                jit_emit_pop_r(&g->e, JIT_RAX);
            }
            jit_emit_load_r_off(&g->e, JIT_RCX, JIT_RDI, 8 * pi);
            jit_emit_store_r_off(&g->e, JIT_RDI, JIT_RAX, 8 * pi);
            int done = jit_label_new(&g->e);
            if (done < 0) { g->failed = 1; return; }
            jit_emit_test_rr(&g->e, JIT_RCX);
            jit_emit_jcc_label(&g->e, JIT_CC_E, done);
            jit_emit_mov_rr(&g->e, JIT_RAX, JIT_RCX);
            emit_call_rax_arg(g, (void *)(uintptr_t)bx_str_release);
            jit_label_bind(&g->e, done);
            return;
        }
        if (vt != JIT_MATH_INT && vt != JIT_MATH_FLOAT && vt != JIT_MATH_BOOL) {
            g->failed = 1;
            return;
        }
        if (tag_type_of(g, rhs) != vt) { g->failed = 1; return; }
        if (vt == JIT_MATH_FLOAT && try_store_acc_float(g, pi, rhs))
            return;
        gen_expr(g, rhs, 0);
        if (g->failed || g->e.overflow) return;
        if (vt == JIT_MATH_FLOAT)
            emit_store_var_float(g, pi, pi);
        else
            emit_store_var(g, pi, pi);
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
        if (vi < 0 || vi >= g->param_count ||
            !jit_site_var_is_local(g->site, vi)) {
            g->failed = 1;
            return;
        }
        if (vt == JIT_MATH_NSTR) {
            /* Gate 4: loop-local str binding.  The local slot is an owned
               reference; a `letx` inside a loop body re-runs every
               iteration, so any previous value in the slot is released
               after the new one is stored (same code as NSTR assignment). */
            if ((g->site->kind != JIT_SITE_LOOP &&
                 g->site->kind != JIT_SITE_FUNC) ||
                tag_type_of(g, rhs) != JIT_MATH_NSTR) {
                g->failed = 1;
                return;
            }
            int owned = expr_owned_nstr(g, rhs);
            gen_nstr(g, rhs);
            if (g->failed || g->e.overflow) return;
            if (!owned) {
                jit_emit_push_r(&g->e, JIT_RAX);
                emit_call_rax_arg(g, (void *)(uintptr_t)bx_str_retain);
                jit_emit_pop_r(&g->e, JIT_RAX);
            }
            jit_emit_load_r_off(&g->e, JIT_RCX, JIT_RDI, 8 * vi);
            jit_emit_store_r_off(&g->e, JIT_RDI, JIT_RAX, 8 * vi);
            int done = jit_label_new(&g->e);
            if (done < 0) { g->failed = 1; return; }
            jit_emit_test_rr(&g->e, JIT_RCX);
            jit_emit_jcc_label(&g->e, JIT_CC_E, done);
            jit_emit_mov_rr(&g->e, JIT_RAX, JIT_RCX);
            emit_call_rax_arg(g, (void *)(uintptr_t)bx_str_release);
            jit_label_bind(&g->e, done);
            return;
        }
        if (vt == JIT_MATH_NONE) {
            if ((g->site->kind != JIT_SITE_LOOP &&
                 g->site->kind != JIT_SITE_FUNC) ||
                tag_type_of(g, rhs) != JIT_MATH_NONE) {
                g->failed = 1;
                return;
            }
            gen_none(g, rhs);
            if (g->failed || g->e.overflow) return;
            jit_emit_xor_rr(&g->e, JIT_RAX, JIT_RAX);
            jit_emit_store_r_off(&g->e, JIT_RDI, JIT_RAX, 8 * vi);
            return;
        }
        if (vt != JIT_MATH_INT && vt != JIT_MATH_FLOAT && vt != JIT_MATH_BOOL) {
            g->failed = 1;
            return;
        }
        if (tag_type_of(g, rhs) != vt) { g->failed = 1; return; }
        if (vt == JIT_MATH_FLOAT && try_store_acc_float(g, vi, rhs))
            return;
        gen_expr(g, rhs, 0);
        if (g->failed || g->e.overflow) return;
        if (vt == JIT_MATH_FLOAT)
            emit_store_var_float(g, vi, vi);
        else
            emit_store_var(g, vi, vi);
        return;
    }

    if (op->family == JOP_IF) {
        int koff = op->a, count = op->b;
        if (count < 2) { g->failed = 1; return; }
        int end_lbl = jit_label_new(&g->e);
        if (end_lbl < 0) { g->failed = 1; return; }
        /* An if without an else ends its condition list on a then-block
           whose fall-through already reaches the merge point, so its
           trailing jump to end_lbl is skipped (it would otherwise jump to
           the very next instruction). */
        int has_else = (count % 2) != 0;
        int k = 0, open_next = -1;
        for (; k + 1 < count; k += 2) {
            if (open_next >= 0) { jit_label_bind(&g->e, open_next); open_next = -1; }
            int next = jit_label_new(&g->e);
            if (next < 0) { g->failed = 1; return; }
            int cond = g->site->kids[koff + k];
            if (!gen_branch_false(g, cond, next)) {
                gen_truthy(g, cond);
                if (g->failed || g->e.overflow) return;
                jit_emit_test_rr(&g->e, JIT_RAX);
                jit_emit_jcc_label(&g->e, JIT_CC_E, next);
            }
            if (g->failed || g->e.overflow) return;
            loop_gen_stmt(g, g->site->kids[koff + k + 1]);
            if (g->failed || g->e.overflow) return;
            if (has_else || k + 2 < count)
                jit_emit_jmp_label(&g->e, end_lbl);
            open_next = next;
        }
        if (open_next >= 0) jit_label_bind(&g->e, open_next);
        if (k < count) loop_gen_stmt(g, g->site->kids[koff + k]);   /* else block */
        if (g->failed || g->e.overflow) return;
        jit_label_bind(&g->e, end_lbl);
        return;
    }

    if (op->family == JOP_LISTPUSH) {
        /* Phase 3: `list.push(list_var, value)` statement.  Evaluate the
           value (its own errors fire first, matching the VM's evaluation of
           the pushed expression before OP_PUSH_LIST), then append it to the
           list in its env slot through bx_jit_list_push.  The target is an
           outer push-only list (list_elem 3): the type pass proved it is
           never read or indexed in this specialization. */
        if (g->site->kind != JIT_SITE_LOOP) { g->failed = 1; return; }
        int vi = op->a, val = op->b;
        if (vi < 0 || vi >= g->param_count ||
            jit_site_var_is_local(g->site, vi) || !g->params ||
            g->params[vi].list_elem != 3 ||
            val < 0 || val >= g->site->op_count) {
            g->failed = 1;
            return;
        }
        int vt = tag_type_of(g, val);
        if (vt == JIT_MATH_ERR) { gen_err(g, val); return; }
        gen_expr(g, val, 0);
        if (g->failed || g->e.overflow) return;
        int vtype;
        if (vt == JIT_MATH_FLOAT) {
            jit_emit_movq_gpr_xmm(&g->e, JIT_RAX, JIT_XMM0);
            vtype = VAL_FLOAT;
        } else if (vt == JIT_MATH_BOOL) {
            vtype = VAL_BOOL;
        } else if (vt == JIT_MATH_INT) {
            vtype = VAL_INT;
        } else {
            g->failed = 1;
            return;
        }
        emit_preserved_call_list_push(g, vi, vtype);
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
        if ((et == JIT_MATH_NSTR || et == JIT_MATH_NONE) &&
            g->site->kind != JIT_SITE_LOOP &&
            g->site->kind != JIT_SITE_FUNC) { g->failed = 1; return; }
        /* Gate 4: a discarded str-returning call result is owned; release
           it after evaluation (none has no payload). */
        int owned = expr_owned_nstr(g, expr);
        gen_expr(g, expr, 0);
        if (g->failed || g->e.overflow) return;
        if (owned)
            emit_call_rax_arg(g, (void *)(uintptr_t)bx_str_release);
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

    /* ── JIT loop-body batch, item 9b: `<~ expr` in an inlined body ──
       Evaluate the returned expression (int/bool in rax, float in xmm0) and
       jump to the call's end label.  The body's other paths (if branches and
       fall-through) reach the final top-level return the same way. */
    if (op->family == JOP_RET) {
        if (g->inline_ret_label < 0) { g->failed = 1; return; }
        int vt = tag_type_of(g, i);
        int ex = op->a;
        /* Gate 4: a top-level function-body return (not an inlined callee
           body, whose inline_ret_label is the call's end label). */
        int is_func_ret = g->site->kind == JIT_SITE_FUNC &&
                          g->func_ret_label >= 0 &&
                          g->inline_ret_label == g->func_ret_label;
        if (is_func_ret && vt == JIT_MATH_NSTR) {
            /* The result slot takes ownership: a borrowed source is
               retained, an owned str-returning call transfers its ref;
               NULL (none at run time) is stored as 0. */
            if (tag_type_of(g, ex) != JIT_MATH_NSTR || g->ret_slot < 0) {
                g->failed = 1;
                return;
            }
            int owned = expr_owned_nstr(g, ex);
            gen_nstr(g, ex);
            if (g->failed || g->e.overflow) return;
            if (!owned) {
                jit_emit_push_r(&g->e, JIT_RAX);
                emit_call_rax_arg(g, (void *)(uintptr_t)bx_str_retain);
                jit_emit_pop_r(&g->e, JIT_RAX);
            }
            jit_emit_store_r_off(&g->e, JIT_RDI, JIT_RAX, g->ret_slot);
            jit_emit_jmp_label(&g->e, g->inline_ret_label);
            return;
        }
        if (is_func_ret && vt == JIT_MATH_NONE) {
            /* A none return has no payload; a body that can also return
               str uses the same NSTR result slot (NULL = none). */
            if (tag_type_of(g, ex) != JIT_MATH_NONE) { g->failed = 1; return; }
            gen_none(g, ex);
            if (g->failed || g->e.overflow) return;
            if (g->ret_slot >= 0) {
                jit_emit_xor_rr(&g->e, JIT_RAX, JIT_RAX);
                jit_emit_store_r_off(&g->e, JIT_RDI, JIT_RAX, g->ret_slot);
            }
            jit_emit_jmp_label(&g->e, g->inline_ret_label);
            return;
        }
        if ((vt != JIT_MATH_INT && vt != JIT_MATH_FLOAT &&
             vt != JIT_MATH_BOOL) ||
            tag_type_of(g, ex) != vt) {
            g->failed = 1;
            return;
        }
        gen_expr(g, ex, 0);
        if (g->failed || g->e.overflow) return;
        jit_emit_jmp_label(&g->e, g->inline_ret_label);
        return;
    }

    /* ── A1: try / catch statement ──
       Layout:  save depth_left (when the site has native calls)
                 [try block]          -- its error blocks jump to catch_lbl
                 jmp end_lbl
       catch_lbl:                     -- rax = message, [rdi+8*slot] = message
                 [catch block]        -- errors here use the outer handler
       end_lbl:
       The handler is pushed while the try block is generated, so every cold
       error block created inside it records this handler and, instead of
       returning status 1, restores the frame and jumps here (see the cold
       block emitters in the compile functions).  `exit`/status 3 never goes
       through an error block, so it stays uncatchable like the VM's OP_EXIT.
       The catch variable's frame slot is only written by those landing pads;
       its value is a string pointer that no numeric op reads. */
    if (op->family == JOP_TRY) {
        int koff = op->a;
        if (koff < 0 || koff + 2 > g->site->kid_count) { g->failed = 1; return; }
        int cv = op->b;
        if (cv < 0 || cv >= g->param_count ||
            !jit_site_var_is_local(g->site, cv)) { g->failed = 1; return; }
        if (g->try_depth >= JIT_TRY_MAX ||
            g->try_all_count >= MAX_TRY_HANDLERS) { g->failed = 1; return; }
        int catch_lbl = jit_label_new(&g->e);
        int end_lbl   = jit_label_new(&g->e);
        if (catch_lbl < 0 || end_lbl < 0) { g->failed = 1; return; }

        int hi = g->try_all_count++;
        JitTryHandler *h = &g->try_all[hi];
        h->catch_label = catch_lbl;
        h->slot = cv;
        h->depth_off = -1;
        if (g->try_depth_base >= 0 &&
            g->try_slot_next * 8 < g->frame_size - g->try_depth_base - 8)
            h->depth_off = g->try_depth_base + 8 * g->try_slot_next++;
        if (g->try_depth_base >= 0 && h->depth_off < 0) { g->failed = 1; return; }
        /* `exit` / `<~` inside a try block are not errors: they jump straight
           out and never consult the handler. */
        if (h->depth_off >= 0) {
            if (g->site->kind == JIT_SITE_LOOP) {
                jit_emit_load_r_off(&g->e, JIT_RCX, JIT_RDI, g->ctx_slot);
                jit_emit_load_r_off(&g->e, JIT_RAX, JIT_RCX,
                                    (int)offsetof(BxNativeCtx, depth_left));
            } else {
                jit_emit_load_r_off(&g->e, JIT_RAX, JIT_RBX,
                                    (int)offsetof(BxNativeCtx, depth_left));
            }
            jit_emit_store_r_off(&g->e, JIT_RDI, JIT_RAX, h->depth_off);
        }
        g->cur_try[g->try_depth++] = hi;
        loop_gen_stmt(g, g->site->kids[koff]);
        g->try_depth--;
        if (g->failed || g->e.overflow) return;
        jit_emit_jmp_label(&g->e, end_lbl);
        jit_label_bind(&g->e, catch_lbl);
        loop_gen_stmt(g, g->site->kids[koff + 1]);
        if (g->failed || g->e.overflow) return;
        jit_label_bind(&g->e, end_lbl);
        return;
    }

    /* ── Item 9c (M3): loops inside function bodies ──
       A loop statement compiles to the same machine-code shape as a loop
       root with its own top/cont/done labels; see loop_gen_loop. */
    if (op->family == JOP_WHILE || op->family == JOP_TIMES ||
        op->family == JOP_EACH) {
        loop_gen_loop(g, i);
        return;
    }

    g->failed = 1;
}

/* P1 sandbox checkpoint.  Emitted only when the instance being compiled has
   a time limit (g_bx_limit_flag != NULL), so unlimited instances keep their
   exact old code.  The stop byte lives at offset 0 of a BxLimitBlock owned by
   the instance (stable address), so a movabs immediate is safe; clobbers
   rax and the flags and jumps to `hit` when the watchdog set the byte. */
static void emit_ckpt(JitEmitter *e, int hit) {
    if (!g_bx_limit_flag) return;
    jit_emit_mov_imm64(e, JIT_RAX, (uint64_t)(uintptr_t)g_bx_limit_flag);
    jit_emit_cmp_mem8_imm8(e, JIT_RAX, 0);
    jit_emit_jcc_label(e, JIT_CC_NE, hit);
}

/* ── Item 9c (M3): loop statement codegen (nested loops) ────────────────
   Emits JOP_WHILE / JOP_TIMES (and would emit JOP_EACH) inside a function
   body.  The shape matches the root-loop codegen in
   jit_loop_compile_site_calls:
     - `cycle while`: bind top, evaluate the condition, test, jump to done;
       `continue` targets top (the condition is tested again);
     - `cycle N`: evaluate the count once into the hidden counter slot,
       bind top, test counter > 0 (float: ucomisd against 0, NaN/<=0 done);
       `continue` targets the decrement label, then the back edge;
     - break jumps to done.
   The enclosing loop targets are saved around the body emission so a
   nested loop's break/continue stay local; `exit` still jumps to the
   function's exit stub and `<~ expr` to the function's return label.
   Item 9c (M4): `cycle each` inside a function body iterates a list
   parameter whose frame slot holds the borrowed BloomValue*; its elements
   were validated uniformly at entry, so the load needs no type guard. */
static void loop_gen_loop(MathGen *g, int i) {
    const JitSite *site = g->site;
    const JitOp *op = &site->ops[i];
    int is_times = op->family == JOP_TIMES;
    int is_each  = op->family == JOP_EACH;
    int saved_top = g->loop_top, saved_done = g->loop_done;

    if (!is_times && !is_each) {
        int top  = jit_label_new(&g->e);
        int done = jit_label_new(&g->e);
        if (top < 0 || done < 0) { g->failed = 1; return; }
        int cond = op->a, body = op->b;
        jit_label_bind(&g->e, top);
        if (g_bx_limit_flag && g->limit_label >= 0)
            emit_ckpt(&g->e, g->limit_label);
        if (!gen_branch_false(g, cond, done)) {
            gen_truthy(g, cond);
            if (g->failed || g->e.overflow) return;
            jit_emit_test_rr(&g->e, JIT_RAX);
            jit_emit_jcc_label(&g->e, JIT_CC_E, done);
        }
        if (g->failed || g->e.overflow) return;
        g->loop_top = top;
        g->loop_done = done;
        loop_gen_stmt(g, body);
        g->loop_top = saved_top;
        g->loop_done = saved_done;
        if (g->failed || g->e.overflow) return;
        jit_emit_jmp_label(&g->e, top);
        jit_label_bind(&g->e, done);
        return;
    }

    if (is_times) {
        int koff = op->b;
        if (koff < 0 || koff + 2 > site->kid_count) { g->failed = 1; return; }
        int counter  = op->a;
        int count_op = site->kids[koff];
        int body     = site->kids[koff + 1];
        int ct = tag_type_of(g, count_op);
        if (ct != JIT_MATH_INT && ct != JIT_MATH_FLOAT) {
            g->failed = 1;
            return;
        }
        int top  = jit_label_new(&g->e);
        int cont = jit_label_new(&g->e);
        int done = jit_label_new(&g->e);
        if (top < 0 || cont < 0 || done < 0) { g->failed = 1; return; }
        gen_expr(g, count_op, 0);
        if (g->failed || g->e.overflow) return;
        if (ct == JIT_MATH_FLOAT)
            jit_emit_movq_gpr_xmm(&g->e, JIT_RAX, JIT_XMM0);
        jit_emit_store_r_off(&g->e, JIT_RDI, JIT_RAX, 8 * counter);
        jit_label_bind(&g->e, top);
        if (g_bx_limit_flag && g->limit_label >= 0)
            emit_ckpt(&g->e, g->limit_label);
        if (ct == JIT_MATH_FLOAT) {
            jit_emit_movsd_load_off(&g->e, JIT_XMM0, JIT_RDI, 8 * counter);
            jit_emit_xorpd(&g->e, JIT_XMM1, JIT_XMM1);
            jit_emit_ucomisd(&g->e, JIT_XMM0, JIT_XMM1);
            jit_emit_jcc_label(&g->e, JIT_CC_BE, done);
        } else {
            jit_emit_load_r_off(&g->e, JIT_RAX, JIT_RDI, 8 * counter);
            jit_emit_cmp_imm8(&g->e, JIT_RAX, 0);
            jit_emit_jcc_label(&g->e, JIT_CC_LE, done);
        }
        g->loop_top = cont;
        g->loop_done = done;
        loop_gen_stmt(g, body);
        g->loop_top = saved_top;
        g->loop_done = saved_done;
        if (g->failed || g->e.overflow) return;
        jit_label_bind(&g->e, cont);
        if (ct == JIT_MATH_FLOAT) {
            jit_emit_movsd_load_off(&g->e, JIT_XMM0, JIT_RDI, 8 * counter);
            jit_emit_mov_imm64(&g->e, JIT_RAX, 1);
            jit_emit_cvtsi2sd(&g->e, JIT_XMM1, JIT_RAX);
            jit_emit_subsd(&g->e, JIT_XMM0, JIT_XMM1);
            jit_emit_movq_gpr_xmm(&g->e, JIT_RAX, JIT_XMM0);
            jit_emit_store_r_off(&g->e, JIT_RDI, JIT_RAX, 8 * counter);
        } else {
            jit_emit_load_r_off(&g->e, JIT_RAX, JIT_RDI, 8 * counter);
            jit_emit_mov_imm64(&g->e, JIT_RCX, 1);
            jit_emit_sub_rr(&g->e, JIT_RAX, JIT_RCX);
            jit_emit_store_r_off(&g->e, JIT_RDI, JIT_RAX, 8 * counter);
        }
        jit_emit_jmp_label(&g->e, top);
        jit_label_bind(&g->e, done);
        return;
    }

    if (is_each) {
        /* Item 9c (M4): same shape as the root `cycle each` codegen, but
           the list pointer comes from the iterable parameter's frame slot
           and there is no element-type deopt (the runner classified the
           list before native code ran and nothing can mutate it). */
        if (site->kind != JIT_SITE_FUNC) { g->failed = 1; return; }
        int koff = op->b;
        if (koff < 0 || koff + 4 > site->kid_count) { g->failed = 1; return; }
        int iter = op->a;
        int body = site->kids[koff + 0];
        int hidx = site->kids[koff + 1];
        int vix  = site->kids[koff + 2];
        int elem = site->kids[koff + 3];
        if (vix == 0xFFFF) vix = -1;
        int et = tag_type_of(g, i);
        if (iter < 0 || iter >= g->param_count ||
            jit_site_var_is_local(site, iter) || !g->params ||
            g->params[iter].list_elem == 0 ||
            hidx < 0 || hidx >= g->param_count ||
            !jit_site_var_is_local(site, hidx) ||
            elem < 0 || elem >= g->param_count ||
            !jit_site_var_is_local(site, elem) ||
            (vix >= 0 && (vix >= g->param_count ||
                          !jit_site_var_is_local(site, vix))) ||
            (et != JIT_MATH_INT && et != JIT_MATH_FLOAT)) {
            g->failed = 1;
            return;
        }
        int top  = jit_label_new(&g->e);
        int cont = jit_label_new(&g->e);
        int done = jit_label_new(&g->e);
        if (top < 0 || cont < 0 || done < 0) { g->failed = 1; return; }
        jit_emit_xor_rr(&g->e, JIT_RAX, JIT_RAX);
        jit_emit_store_r_off(&g->e, JIT_RDI, JIT_RAX, 8 * hidx);
        jit_label_bind(&g->e, top);
        if (g_bx_limit_flag && g->limit_label >= 0)
            emit_ckpt(&g->e, g->limit_label);
        jit_emit_load_r_off(&g->e, JIT_RCX, JIT_RDI, 8 * iter); /* list ptr  */
        jit_emit_load_r32_off(&g->e, JIT_RDX, JIT_RCX, 16);     /* len (u32) */
        jit_emit_load_r_off(&g->e, JIT_RAX, JIT_RDI, 8 * hidx); /* index     */
        jit_emit_cmp_rr(&g->e, JIT_RAX, JIT_RDX);
        jit_emit_jcc_label(&g->e, JIT_CC_AE, done);            /* idx >= len */
        jit_emit_load_r_off(&g->e, JIT_RCX, JIT_RCX, 8);        /* items ptr */
        jit_emit_mov_imm64(&g->e, JIT_RDX, sizeof(BloomValue));
        jit_emit_imul_rr(&g->e, JIT_RAX, JIT_RDX);
        jit_emit_add_rr(&g->e, JIT_RAX, JIT_RCX);              /* &items[idx] */
        jit_emit_load_r_off(&g->e, JIT_RAX, JIT_RAX, 8);        /* payload   */
        jit_emit_store_r_off(&g->e, JIT_RDI, JIT_RAX, 8 * elem);
        if (vix >= 0) {
            jit_emit_load_r_off(&g->e, JIT_RAX, JIT_RDI, 8 * hidx);
            jit_emit_store_r_off(&g->e, JIT_RDI, JIT_RAX, 8 * vix);
        }
        g->loop_top = cont;
        g->loop_done = done;
        loop_gen_stmt(g, body);
        g->loop_top = saved_top;
        g->loop_done = saved_done;
        if (g->failed || g->e.overflow) return;
        jit_label_bind(&g->e, cont);
        jit_emit_load_r_off(&g->e, JIT_RAX, JIT_RDI, 8 * hidx);
        jit_emit_mov_imm64(&g->e, JIT_RCX, 1);
        jit_emit_add_rr(&g->e, JIT_RAX, JIT_RCX);
        jit_emit_store_r_off(&g->e, JIT_RDI, JIT_RAX, 8 * hidx);
        jit_emit_jmp_label(&g->e, top);
        jit_label_bind(&g->e, done);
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
    /* A5: frame memory must hold the current value of every register-
       allocated variable before the env writeback loop reads it.  Only
       real (non-local) variables have an env slot to write back. */
    for (int i = 0; i < nvars && i < JIT_MAX_PARAMS; i++)
        if (g->var_reg[i] >= 0 && !jit_site_var_is_local(g->site, i))
            jit_emit_store_r_off(&g->e, JIT_RDI, (JitReg)g->var_reg[i], 8 * i);
    for (int i = 0; i < nvars && i < JIT_MAX_PARAMS; i++)
        if (g->freg[i] >= 0 && !jit_site_var_is_local(g->site, i))
            jit_emit_movsd_store_off(&g->e, JIT_RDI, (JitXmm)g->freg[i], 8 * i);
    for (int i = 0; i < nvars; i++) {
        /* Item 4: loop-body locals have no env slot (nothing to write back). */
        if (jit_site_var_is_local(g->site, i)) continue;
        if (g->params && i < g->param_count &&
            (g->params[i].list_elem || g->params[i].is_str ||
             g->params[i].is_handle)) continue;
        jit_emit_load_r_off(&g->e, JIT_RAX, JIT_RSI, 8 * i);   /* slot ptr */
        jit_emit_load_r_off(&g->e, JIT_RCX, JIT_RDI, 8 * i);   /* value    */
        jit_emit_store_r_off(&g->e, JIT_RAX, JIT_RCX, 8);      /* payload  */
    }
}

/* Gate 4: release an owned NSTR frame slot (NULL-safe) and zero it so a
   later sweep cannot release it twice.  rax/rcx are scratch; rdi is the
   frame base and rsi the loop slots pointer, both preserved. */
static void loop_emit_release_slot(MathGen *g, int off) {
    if (off < 0 || g->failed || g->e.overflow) return;
    int skip = jit_label_new(&g->e);
    if (skip < 0) { g->failed = 1; return; }
    jit_emit_load_r_off(&g->e, JIT_RAX, JIT_RDI, off);
    jit_emit_test_rr(&g->e, JIT_RAX);
    jit_emit_jcc_label(&g->e, JIT_CC_E, skip);
    jit_emit_xor_rr(&g->e, JIT_RCX, JIT_RCX);
    jit_emit_store_r_off(&g->e, JIT_RDI, JIT_RCX, off);
    emit_call_rax_arg(g, (void *)(uintptr_t)bx_str_release);
    jit_label_bind(&g->e, skip);
}

/* Release the transient owned compare operands (caught landings release
   only these, never live local slots). */
static void loop_emit_release_temps(MathGen *g) {
    if (g->otmp_off >= 0) loop_emit_release_slot(g, g->otmp_off);
    if (g->otmp2_off >= 0) loop_emit_release_slot(g, g->otmp2_off);
}

/* Release every owned NSTR local slot (locals bound by an NSTR `letx`,
   in loop and function bodies alike) and then the transient compare
   operands.  Used on every uncaught exit path: clean exit, deopt, error
   and exit (Gate 4). */
static void loop_emit_release_locals(MathGen *g, int param_count) {
    if (g->site->kind == JIT_SITE_LOOP || g->site->kind == JIT_SITE_FUNC) {
        for (int vi = 0; vi < param_count && vi < JIT_MAX_PARAMS; vi++) {
            int is_nstr = 0;
            for (int oi = 0; oi < g->site->op_count; oi++) {
                const JitOp *o = &g->site->ops[oi];
                if (o->family == JOP_LETX && o->a == vi &&
                    jit_tag_type(g->tags[oi]) == JIT_TY_NSTR) { is_nstr = 1; break; }
            }
            if (is_nstr) loop_emit_release_slot(g, 8 * vi);
        }
    }
    loop_emit_release_temps(g);
}

/* Item 9c tuning: 1 when loop_emit_release_locals would actually emit code
   (an owned NSTR local or a transient owned compare temp).  Numeric bodies
   — fib, evenodd, sum and friends — have none, so their exit paths can move
   the result / status directly instead of staging it through the stack. */
static int release_would_emit(const MathGen *g, int param_count) {
    if (g->otmp_off >= 0 || g->otmp2_off >= 0) return 1;
    if (g->site->kind == JIT_SITE_LOOP || g->site->kind == JIT_SITE_FUNC) {
        for (int vi = 0; vi < param_count && vi < JIT_MAX_PARAMS; vi++) {
            for (int oi = 0; oi < g->site->op_count; oi++) {
                const JitOp *o = &g->site->ops[oi];
                if (o->family == JOP_LETX && o->a == vi &&
                    jit_tag_type(g->tags[oi]) == JIT_TY_NSTR) return 1;
            }
        }
    }
    return 0;
}

static void loop_emit_epilogue(MathGen *g) {
    /* J1 (D5 for loop frames): every normal return trims the shared cleanup
       list back to this frame's mark so entries never outlive the frame
       whose slots they point at.  The shared ctx pointer lives in the frame
       (ctx_slot); rcx/rdx are scratch and the return status in rax is
       untouched.  rdi is still the frame base here. */
    if (g->cleanup_mark_off >= 0) {
        jit_emit_load_r_off(&g->e, JIT_RCX, JIT_RDI, g->ctx_slot);
        jit_emit_load_r_off(&g->e, JIT_RDX, JIT_RDI, g->cleanup_mark_off);
        jit_emit_store_r_off(&g->e, JIT_RCX, JIT_RDX,
                             (int)offsetof(BxNativeCtx, cleanup_count));
    }
    jit_emit_mov_rr(&g->e, JIT_RSP, JIT_RBP);
    for (int ri = g->nregs - 1; ri >= 0; ri--)
        jit_emit_pop_r(&g->e, jit_alloc_regs[ri]);
    jit_emit_pop_r(&g->e, JIT_RBP);
    jit_emit_pop_r(&g->e, JIT_RBX);
    jit_emit_ret(&g->e);
}

JitLoop *jit_loop_compile_site_calls(const JitSite *site,
                                     const JitMathParam *params,
                                     int param_count,
                                     JitCallResolveFn resolve, void *rctx) {
    /* A2: a top-level if block site shares the loop frame ABI and statement
       generator; its root is one JOP_IF and it has no loop labels/targets. */
    int is_block = site && site->kind == JIT_SITE_BLOCK;
    if (!site || (site->kind != JIT_SITE_LOOP && !is_block)) return NULL;
    if (param_count < 0 || param_count > JIT_MAX_PARAMS) return NULL;
    if (site->op_count == 0 || site->root >= site->op_count) return NULL;
    const JitOp *root = &site->ops[site->root];
    if (is_block) {
        if (root->family != JOP_IF) return NULL;
    } else if (root->family != JOP_WHILE && root->family != JOP_TIMES &&
               root->family != JOP_EACH) return NULL;

    /* Item 9c (M2): loop sites can mix 9b inline calls and native calls
       (JIT_CALL_NATIVE records use the loop's callee table). */
    int has_native = 0;
    for (int c = 0; c < site->call_count; c++)
        if (site->calls[c].state == JIT_CALL_NATIVE ||
            site->calls[c].state == JIT_CALL_FOREIGN) has_native = 1;
    if (has_native && site->call_count > JIT_MAX_CALL_SITES) return NULL;

    uint16_t *tags = (uint16_t *)malloc((size_t)site->op_count * sizeof(uint16_t));
    if (!tags) return NULL;
    if (!jit_site_typecheck_ex(site, params, param_count, tags, resolve,
                               rctx)) {
        free(tags);
        return NULL;
    }
    /* Item 8a: a `cycle N` root carries the hidden counter local, the count
       expression and the body in its kids; a `cycle while` root carries the
       condition and the body directly.  Item 8b: a `cycle each` root carries
       the list variable in `a` and its body, hidden index counter, optional
       visible index local and element local in its kids. */
    int is_times = !is_block && root->family == JOP_TIMES;
    int is_each  = !is_block && root->family == JOP_EACH;
    int cond = (is_times || is_block) ? -1 : (int)root->a;
    int body = -1, counter = -1, count_op = -1;
    int iter_var = -1, hidx = -1, vix = -1, elem = -1, elem_float = 0;
    if (is_block) {
        /* no loop preamble; the root JOP_IF is emitted as one statement */
    } else if (is_times) {
        counter  = root->a;
        count_op = site->kids[root->b];
        body     = site->kids[root->b + 1];
    } else if (is_each) {
        iter_var = root->a;
        body     = site->kids[root->b + 0];
        hidx     = site->kids[root->b + 1];
        vix      = site->kids[root->b + 2];
        elem     = site->kids[root->b + 3];
        if (vix == 0xFFFF) vix = -1;
        elem_float = jit_tag_type(tags[site->root]) == JIT_TY_FLOAT;
        if (iter_var < 0 || iter_var >= param_count || !params ||
            jit_site_var_is_local(site, iter_var) ||
            params[iter_var].list_elem == 0 || hidx < 0 || elem < 0) {
            free(tags);
            return NULL;
        }
    } else {
        body = root->b;
    }

    JitBuf *buf = jitbuf_new(8192);
    if (!buf) { free(tags); return NULL; }
    MathGen g;
    memset(&g, 0, sizeof(g));
    g.fst_slot = -1;
    g.site = site;
    g.tags = tags;
    g.params = params;
    g.param_count = param_count;
    plan_fconst(&g);
    g.loop_top = -1;
    g.loop_done = -1;
    g.deopt_label = -1;
    g.exit_label = -1;
    g.inline_ret_label = -1;
    g.calslot = -1;
    g.capslot = -1;
    g.args_off = -1;
    g.slots_slot = -1;
    g.ctx_slot = -1;
    g.status_off = 8 * param_count;
    g.ret_status_label = -1;
    g.limit_label = -1;
    g.func_ret_label = -1;
    g.ret_slot = -1;
    g.otmp_off = -1;
    g.otmp2_off = -1;
    g.cleanup_mark_off = -1;
    /* Gate 4: comparisons of owned str-returning call results keep the
       transient pointers in two scratch slots so an error while evaluating
       the other operand releases them from the exit sweep / landing pad. */
    int has_owned_nstr = 0;
    for (int i = 0; i < site->op_count; i++) {
        const JitOp *o = &site->ops[i];
        if (o->family != JOP_CALL || o->a >= site->call_count) continue;
        const JitCall *c = &site->calls[o->a];
        if (c->state == JIT_CALL_FOREIGN && c->ffi_ret_type == FFI_STR &&
            jit_tag_type(tags[i]) == JIT_TY_NSTR) has_owned_nstr = 1;
    }
    /* Item 9c (M2): a loop with native calls gets the call frame area after
       the value array: status out-pointer (existing slot), saved shared ctx
       pointer, saved slots pointer, the outgoing args and the +8 scratch at
       [rbp-8] for emit_preserved_call.  The fast ABI keeps no child context
       in the frame: the shared ctx and the callee's edge table/captures
       travel in registers. */
    int frame = 8 * param_count + 16;
    if (has_native) {
        g.ctx_slot   = 8 * param_count + 8;
        g.slots_slot = 8 * param_count + 16;
        g.args_off   = 8 * param_count + 24;   /* 64-byte outgoing args   */
        frame        = 8 * param_count + 96;   /* +8 scratch at [rbp-8]   */
    }
    /* A1: one 8-byte slot per try/catch in the site saves the shared call
       depth on try entry (only needed when a ctx exists, i.e. has_native).
       8 bytes of top padding keep [rbp-8] free for emit_preserved_call. */
    g.try_depth_base = -1;
    if (has_native) {
        int ntry = 0;
        for (int i = 0; i < site->op_count; i++)
            if (site->ops[i].family == JOP_TRY) ntry++;
        if (ntry > MAX_TRY_HANDLERS) { jitbuf_free(buf); free(tags); return NULL; }
        if (ntry > 0) {
            int add = 8 * ntry + 8;
            if (add % 16) add += 8;            /* keep frame mod 16 unchanged */
            g.try_depth_base = frame;
            frame += add;
        }
    }
    /* Float constant shelf: appended above the call/try areas.  The extra 8
       bytes keep [rbp-8] free for emit_preserved_call (the top of the frame
       is always the scratch slot after the alignment pad). */
    if (g.fconst_n > 0) {
        g.fconst_base = frame;
        frame += 8 * g.fconst_n + 8;
    }
    /* Gate 4: two owned-NSTR comparison scratch slots (+8 top padding to
       keep [rbp-8] free for the preserved-call scratch). */
    if (has_owned_nstr) {
        g.otmp_off  = frame;
        g.otmp2_off = frame + 8;
        frame += 24;
    }
    /* J1: collect every owned NSTR frame slot of this loop (local bindings
       and the transient compare operands), like the function-body D5 list.
       The loop's shared ctx (BxNativeCtx) receives their addresses so an
       abort longjmp out of native code can release them; reserve one word
       for the frame's cleanup mark.  A call-free loop has no ctx slot yet,
       so reserve one for the saved ctx pointer.  The mark is followed by an
       8-byte top pad so [rbp-8] stays free for emit_preserved_call (J1a:
       the function layout could put the mark at [rbp-8]). */
    int cleanup_slots[JIT_MAX_PARAMS + 3];
    int cleanup_n = 0;
    for (int vi = 0; vi < site->var_count && vi < JIT_MAX_PARAMS; vi++) {
        for (int oi = 0; oi < site->op_count; oi++) {
            const JitOp *o = &site->ops[oi];
            if (o->family == JOP_LETX && o->a == vi &&
                jit_tag_type(tags[oi]) == JIT_TY_NSTR) {
                cleanup_slots[cleanup_n++] = 8 * vi;
                break;
            }
        }
    }
    if (g.otmp_off >= 0) {
        cleanup_slots[cleanup_n++] = g.otmp_off;
        cleanup_slots[cleanup_n++] = g.otmp2_off;
    }
    if (cleanup_n > 0) {
        if (g.ctx_slot < 0) {
            g.ctx_slot = frame;
            frame += 8;
        }
        g.cleanup_mark_off = frame;
        frame += 16;                           /* mark + [rbp-8] top pad   */
    }
    g.frame_size = frame;
    alloc_local_regs(&g);
    /* Keep rsp 16-byte aligned at the frame base: entry rsp%16==8, then the
       prologue pushes rbx, rbp and nregs hot-local registers, so the frame
       size must satisfy (8 - 8*nregs - frame) % 16 == 0.  With that, a call
       made at base stack depth (every native/foreign call site: argument
       slot pushes are balanced by the time of the call) needs no per-call
       stack realignment. */
    if (((frame + 8 * g.nregs) & 15) != 8) frame += 8;
    g.frame_size = frame;
    jit_emit_init(&g.e, buf);

    int fb   = jit_label_new(&g.e);
    int top  = jit_label_new(&g.e);
    int done = jit_label_new(&g.e);
    int cont = jit_label_new(&g.e);       /* item 8a: `cycle N` decrement */
    /* P1: cold block for loops nested in this site (loop_gen_loop jumps here);
       the loop's own header checkpoints jump here too. */
    int ck   = g_bx_limit_flag ? jit_label_new(&g.e) : -1;
    if (fb < 0 || top < 0 || done < 0 || cont < 0 ||
        (g_bx_limit_flag && ck < 0)) {
        jit_emit_free(&g.e);
        jitbuf_free(buf);
        free(tags);
        return NULL;
    }
    g.limit_label = ck;
    if (has_native) {
        g.ret_status_label = jit_label_new(&g.e);
        if (g.ret_status_label < 0) {
            jit_emit_free(&g.e);
            jitbuf_free(buf);
            free(tags);
            return NULL;
        }
    }
    /* Item 8a: in `cycle N`, `continue` skips to the counter decrement (the
       VM patches continue jumps to just before `counter -= 1`), while in
       `cycle while` it goes back to the condition test.  Item 8b: in
       `cycle each`, `continue` skips the element load and goes to the hidden
       index increment, exactly where the VM patches continue jumps. */
    if (is_block) {
        g.loop_top = -1;                   /* A2: no loop control in a block */
        g.loop_done = -1;
    } else {
        g.loop_top = (is_times || is_each) ? cont : top;
        g.loop_done = done;
    }
    /* Item 3: a list element type guard can deopt to this label (return 2). */
    g.deopt_label = fb;

    /* rbx = err slot, rsi = env slot pointers, rdi = local value array.
       Item 5: the third argument (rdx) is the status out-parameter for
       `exit`; it is kept in the frame slot right after the value array. */
    jit_emit_push_r(&g.e, JIT_RBX);
    jit_emit_push_r(&g.e, JIT_RBP);
    for (int ri = 0; ri < g.nregs; ri++)
        jit_emit_push_r(&g.e, jit_alloc_regs[ri]);
    jit_emit_mov_rr(&g.e, JIT_RBP, JIT_RSP);
    /* Item 9a: +8 scratch slot for emit_preserved_call (saved rsp at
       [rbp - 8]); the status out-parameter stays at [rdi + 8*param_count].
       Item 9c (M2): a loop with native calls also saves the incoming ctx
       (rcx) and the slots pointer, so both are reloaded after a callee. */
    if (frame > 0) {
        if (frame <= 127) jit_emit_sub_rsp(&g.e, frame);
        else              jit_emit_sub_rsp32(&g.e, frame);
    }
    jit_emit_mov_rr(&g.e, JIT_RBX, JIT_RSI);
    jit_emit_mov_rr(&g.e, JIT_RSI, JIT_RDI);
    jit_emit_mov_rr(&g.e, JIT_RDI, JIT_RSP);
    jit_emit_store_r_off(&g.e, JIT_RDI, JIT_RDX, 8 * param_count);
    if (g.ctx_slot >= 0)
        jit_emit_store_r_off(&g.e, JIT_RDI, JIT_RCX, g.ctx_slot);
    if (has_native)
        jit_emit_store_r_off(&g.e, JIT_RDI, JIT_RSI, g.slots_slot);
    /* Gate 4: owned NSTR locals and scratch slots start as NULL so every
       exit sweep and catch landing can release them safely even before a
       `letx` has run (the entry-guard deopt target jumps to the sweep). */
    jit_emit_xor_rr(&g.e, JIT_RAX, JIT_RAX);
    for (int i = 0; i < param_count; i++)
        if (jit_site_var_is_local(site, i))
            jit_emit_store_r_off(&g.e, JIT_RDI, JIT_RAX, 8 * i);
    if (g.otmp_off >= 0) {
        jit_emit_store_r_off(&g.e, JIT_RDI, JIT_RAX, g.otmp_off);
        jit_emit_store_r_off(&g.e, JIT_RDI, JIT_RAX, g.otmp2_off);
    }
    emit_fconst_init(&g);
    /* J1: register this frame's owned NSTR slots with the shared ctx so an
       abort longjmp out of native code can release them.  rsi (slots) is
       preserved; rdi is restored to the frame base afterwards.  Two pushes
       keep rsp 16-byte aligned for the call. */
    if (g.cleanup_mark_off >= 0 && !g.failed && !g.e.overflow) {
        jit_emit_push_r(&g.e, JIT_RSI);
        jit_emit_push_r(&g.e, JIT_RSI);
        for (int k = 0; k < cleanup_n; k++) {
            jit_emit_lea_rbp(&g.e, JIT_RDI, -g.frame_size);
            jit_emit_load_r_off(&g.e, JIT_RDI, JIT_RDI, g.ctx_slot);
            jit_emit_lea_rbp(&g.e, JIT_RSI, cleanup_slots[k] - g.frame_size);
            jit_emit_call_abs(&g.e, (void *)(uintptr_t)bx_jit_cleanup_add);
            if (k == 0) {
                jit_emit_lea_rbp(&g.e, JIT_RCX,
                                 g.cleanup_mark_off - g.frame_size);
                jit_emit_store_r_off(&g.e, JIT_RCX, JIT_RAX, 0);
            }
        }
        jit_emit_lea_rbp(&g.e, JIT_RDI, -g.frame_size);
        jit_emit_pop_r(&g.e, JIT_RSI);
        jit_emit_pop_r(&g.e, JIT_RSI);
    }

    /* Entry guards (before any mutation): slot type must equal the
       specialized type, then copy the payload into the local array.  An
       item-3 list parameter is guarded as VAL_LIST and its frame slot holds
       the items pointer (gen_index_load re-reads items/len from the slot). */
    for (int i = 0; i < param_count; i++) {
        /* Item 4: loop-body locals have no env slot and no entry value. */
        if (jit_site_var_is_local(site, i)) continue;
        int want = params[i].list_elem ? VAL_LIST
                 : (params[i].is_str ? VAL_STR
                    : (params[i].is_handle ? VAL_HANDLE
                       : (params[i].is_bool ? VAL_BOOL
                          : (params[i].is_float ? VAL_FLOAT : VAL_INT))));
        jit_emit_load_r_off(&g.e, JIT_RAX, JIT_RSI, 8 * i);
        jit_emit_load_r32_off(&g.e, JIT_RCX, JIT_RAX, 0);
        jit_emit_cmp_imm8(&g.e, JIT_RCX, want);
        jit_emit_jcc_label(&g.e, JIT_CC_NE, fb);
        /* A2: a bool payload is a 4-byte int in the union; load it with a
           32-bit move so the frame slot holds a clean 0/1 (zero-extended),
           never stale upper union bytes from an earlier value. */
        if (params[i].is_bool)
            jit_emit_load_r32_off(&g.e, JIT_RDX, JIT_RAX, 8);
        else
            jit_emit_load_r_off(&g.e, JIT_RDX, JIT_RAX, 8);
        jit_emit_store_r_off(&g.e, JIT_RDI, JIT_RDX, 8 * i);
    }
    /* A5: seed the register-allocated variables from their entry slots. */
    for (int i = 0; i < param_count; i++)
        if (g.var_reg[i] >= 0)
            jit_emit_load_r_off(&g.e, (JitReg)g.var_reg[i], JIT_RDI, 8 * i);
    emit_reload_fregs(&g, JIT_RDI);

    if (is_block) {
        /* A2: emit the single JOP_IF (with its branch scopes already lowered
           to native locals by the builder), then fall into the shared
           writeback / normal-exit path. */
        loop_gen_stmt(&g, site->root);
        if (!g.failed && !g.e.overflow)
            jit_emit_jmp_label(&g.e, done);
    } else if (!is_times && !is_each) {
        jit_label_bind(&g.e, top);
        if (ck >= 0) emit_ckpt(&g.e, ck);
        if (!gen_branch_false(&g, cond, done)) {
            gen_truthy(&g, cond);
            if (!g.failed && !g.e.overflow) {
                jit_emit_test_rr(&g.e, JIT_RAX);
                jit_emit_jcc_label(&g.e, JIT_CC_E, done);
            }
        }
        if (!g.failed && !g.e.overflow) {
            loop_gen_stmt(&g, body);
            if (!g.failed && !g.e.overflow)
                jit_emit_jmp_label(&g.e, top);
        }
    } else if (is_times) {
        /* ── JIT loop-body batch, item 8a: `cycle N` ──
           Evaluate the count once (int in rax, float in xmm0) and store its
           payload into the hidden counter frame slot; the counter is layout-
           identical to a frame local (8 bytes), so it is stored as raw bits.
           The VM's hidden counter starts as the count value and its loop
           test is `counter > 0` with the usual numeric compare:
             int:   signed  rax <= 0  -> done   (cmp 0 / jle)
             float: ucomisd counter, 0; CF or ZF -> done (jbe) — also true
                    for NaN (unordered), so a NaN count runs zero times,
                    exactly like the VM's `NaN > 0` being false.
           Each iteration the counter is decremented by int 1 (float:
           subtract 1.0), after the body and after the `continue` label, then
           the condition is retested. */
        int ct = tag_type_of(&g, count_op);
        gen_expr(&g, count_op, 0);
        if (!g.failed && !g.e.overflow) {
            if (ct == JIT_MATH_FLOAT)
                jit_emit_movq_gpr_xmm(&g.e, JIT_RAX, JIT_XMM0);
            jit_emit_store_r_off(&g.e, JIT_RDI, JIT_RAX, 8 * counter);
        }
        if (!g.failed && !g.e.overflow) {
            jit_label_bind(&g.e, top);
            if (ck >= 0) emit_ckpt(&g.e, ck);
            if (ct == JIT_MATH_FLOAT) {
                jit_emit_movsd_load_off(&g.e, JIT_XMM0, JIT_RDI, 8 * counter);
                jit_emit_xorpd(&g.e, JIT_XMM1, JIT_XMM1);
                jit_emit_ucomisd(&g.e, JIT_XMM0, JIT_XMM1);
                jit_emit_jcc_label(&g.e, JIT_CC_BE, done);
            } else {
                jit_emit_load_r_off(&g.e, JIT_RAX, JIT_RDI, 8 * counter);
                jit_emit_cmp_imm8(&g.e, JIT_RAX, 0);
                jit_emit_jcc_label(&g.e, JIT_CC_LE, done);
            }
            loop_gen_stmt(&g, body);
        }
        if (!g.failed && !g.e.overflow) {
            jit_label_bind(&g.e, cont);
            if (ct == JIT_MATH_FLOAT) {
                jit_emit_movsd_load_off(&g.e, JIT_XMM0, JIT_RDI, 8 * counter);
                jit_emit_mov_imm64(&g.e, JIT_RAX, 1);
                jit_emit_cvtsi2sd(&g.e, JIT_XMM1, JIT_RAX);
                jit_emit_subsd(&g.e, JIT_XMM0, JIT_XMM1);
                jit_emit_movq_gpr_xmm(&g.e, JIT_RAX, JIT_XMM0);
                jit_emit_store_r_off(&g.e, JIT_RDI, JIT_RAX, 8 * counter);
            } else {
                jit_emit_load_r_off(&g.e, JIT_RAX, JIT_RDI, 8 * counter);
                jit_emit_mov_imm64(&g.e, JIT_RCX, 1);
                jit_emit_sub_rr(&g.e, JIT_RAX, JIT_RCX);
                jit_emit_store_r_off(&g.e, JIT_RDI, JIT_RAX, 8 * counter);
            }
            jit_emit_jmp_label(&g.e, top);
        }
    } else {
        /* ── JIT loop-body batch, item 8b: `cycle each` over a list ──
           The VM evaluates the iterable once, starts a hidden index at 0 and
           loops while `index < len(iterable)`; each iteration binds the loop
           variable(s) in their own scope and the index is incremented after
           the body (continue jumps to the increment).  The native loop is the
           same shape: the hidden index local starts at 0, `top` compares it
           (unsigned) against the list's len (slot+16), the element at
           items[index] is type-guarded (a mismatch deopts, nothing written
           back) and loaded into the element local's frame slot; the visible
           index local (two-variable form) gets a copy of the hidden index,
           so assigning to it in the body never moves the hidden counter.
           The list slot itself is read-only and skipped by writeback. */
        jit_emit_xor_rr(&g.e, JIT_RAX, JIT_RAX);
        jit_emit_store_r_off(&g.e, JIT_RDI, JIT_RAX, 8 * hidx);
        jit_label_bind(&g.e, top);
        if (ck >= 0) emit_ckpt(&g.e, ck);
        jit_emit_load_r_off(&g.e, JIT_RCX, JIT_RSI, 8 * iter_var);  /* slot ptr  */
        jit_emit_load_r32_off(&g.e, JIT_RDX, JIT_RCX, 16);          /* len (u32) */
        jit_emit_load_r_off(&g.e, JIT_RAX, JIT_RDI, 8 * hidx);      /* index     */
        jit_emit_cmp_rr(&g.e, JIT_RAX, JIT_RDX);
        jit_emit_jcc_label(&g.e, JIT_CC_AE, done);                  /* idx >= len */
        jit_emit_load_r_off(&g.e, JIT_RCX, JIT_RCX, 8);             /* items ptr */
        jit_emit_mov_imm64(&g.e, JIT_RDX, sizeof(BloomValue));
        jit_emit_imul_rr(&g.e, JIT_RAX, JIT_RDX);
        jit_emit_add_rr(&g.e, JIT_RAX, JIT_RCX);                    /* &items[idx] */
        jit_emit_load_r32_off(&g.e, JIT_RDX, JIT_RAX, 0);           /* element type */
        jit_emit_cmp_imm8(&g.e, JIT_RDX, elem_float ? VAL_FLOAT : VAL_INT);
        jit_emit_jcc_label(&g.e, JIT_CC_NE, fb);
        jit_emit_load_r_off(&g.e, JIT_RAX, JIT_RAX, 8);             /* payload */
        jit_emit_store_r_off(&g.e, JIT_RDI, JIT_RAX, 8 * elem);
        if (vix >= 0) {
            jit_emit_load_r_off(&g.e, JIT_RAX, JIT_RDI, 8 * hidx);
            jit_emit_store_r_off(&g.e, JIT_RDI, JIT_RAX, 8 * vix);
        }
        loop_gen_stmt(&g, body);
        if (!g.failed && !g.e.overflow) {
            jit_label_bind(&g.e, cont);
            jit_emit_load_r_off(&g.e, JIT_RAX, JIT_RDI, 8 * hidx);
            jit_emit_mov_imm64(&g.e, JIT_RCX, 1);
            jit_emit_add_rr(&g.e, JIT_RAX, JIT_RCX);
            jit_emit_store_r_off(&g.e, JIT_RDI, JIT_RAX, 8 * hidx);
            jit_emit_jmp_label(&g.e, top);
        }
    }
    if (!g.failed && !g.e.overflow) {
        if (ck >= 0) {
            /* P1 time limit fired at a loop-header checkpoint: release owned
               locals (like the exit stub; the runner stops right away) and
               return status 4 so the VM call site raises the uncatchable
               limit error. */
            jit_label_bind(&g.e, ck);
            loop_emit_release_locals(&g, param_count);
            jit_emit_mov_imm64(&g.e, JIT_RAX, 4);
            loop_emit_epilogue(&g);
        }
        jit_label_bind(&g.e, done);
        loop_emit_release_locals(&g, param_count);
        loop_emit_writeback(&g, param_count);
        jit_emit_xor_rr(&g.e, JIT_RAX, JIT_RAX);       /* return 0: done */
        if (has_native) {
            /* Item 9c (M2): propagated status (1 from a callee error, 3
               from a callee's exit) arrives with rax = status. */
            jit_label_bind(&g.e, g.ret_status_label);
        }
        loop_emit_epilogue(&g);
        jit_label_bind(&g.e, fb);
        loop_emit_release_locals(&g, param_count);
        jit_emit_mov_imm64(&g.e, JIT_RAX, 2);          /* return 2: deopt */
        loop_emit_epilogue(&g);
        for (int i = 0; i < g.err_count; i++) {
            jit_label_bind(&g.e, g.err_label[i]);
            int hi = g.err_try[i];
            if (hi >= 0) {
                /* A1: caught by an enclosing try block.  Only transient
                   owned compare operands are released; live locals stay. */
                emit_landing_setup(&g);
                jit_emit_mov_imm64(&g.e, JIT_RAX, (uint64_t)(uintptr_t)g.err_msg[i]);
                jit_emit_push_r(&g.e, JIT_RAX);
                loop_emit_release_temps(&g);
                jit_emit_pop_r(&g.e, JIT_RAX);
                emit_landing_jump(&g, &g.try_all[hi], 1);
                continue;
            }
            loop_emit_release_locals(&g, param_count);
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
        /* Item 9a: dynamic error blocks (negative sqrt): xmm0 holds the
           offending double; format the VM's message, store msg/line/col
           and return 1, with the same writeback as a static error block. */
        for (int i = 0; i < g.dyn_count; i++) {
            jit_label_bind(&g.e, g.dyn_label[i]);
            int hi = g.dyn_try[i];
            if (hi >= 0) {
                /* A1: caught by an enclosing try block. */
                emit_preserved_call(&g, dyn_formatter(&g, i));
                emit_landing_setup(&g);
                jit_emit_push_r(&g.e, JIT_RAX);
                loop_emit_release_temps(&g);
                jit_emit_pop_r(&g.e, JIT_RAX);
                emit_landing_jump(&g, &g.try_all[hi], 1);
                continue;
            }
            emit_preserved_call(&g, dyn_formatter(&g, i));
            jit_emit_push_r(&g.e, JIT_RAX);
            loop_emit_release_locals(&g, param_count);
            loop_emit_writeback(&g, param_count);
            jit_emit_pop_r(&g.e, JIT_RAX);
            jit_emit_store_r(&g.e, JIT_RBX, JIT_RAX);
            jit_emit_mov_imm64(&g.e, JIT_RAX, (uint64_t)(long long)g.dyn_line[i]);
            jit_emit_store_r_off(&g.e, JIT_RBX, JIT_RAX, 8);
            jit_emit_mov_imm64(&g.e, JIT_RAX, (uint64_t)(long long)g.dyn_col[i]);
            jit_emit_store_r_off(&g.e, JIT_RBX, JIT_RAX, 16);
            jit_emit_mov_imm64(&g.e, JIT_RAX, 1);      /* return 1: error */
            loop_emit_epilogue(&g);
        }
        /* Native JIT FFI: cold blocks for an int32 argument out of range.
           rax holds the offending value on entry; the block formats the
           exact VM message and either lands in an enclosing catch block or
           writes the frame slots back and returns status 1. */
        for (int i = 0; i < g.ffi_err_count; i++) {
            jit_label_bind(&g.e, g.ffi_err_label[i]);
            int hi = g.ffi_err_try[i];
            jit_emit_mov_rr(&g.e, JIT_RDX, JIT_RAX);   /* value -> rdx */
            if (hi >= 0) {
                emit_ffi_message(&g, i);
                emit_landing_setup(&g);
                jit_emit_push_r(&g.e, JIT_RAX);
                loop_emit_release_temps(&g);
                jit_emit_pop_r(&g.e, JIT_RAX);
                emit_landing_jump(&g, &g.try_all[hi], 1);
                continue;
            }
            /* Message first: release_locals and writeback clobber rax/rdx. */
            emit_ffi_message(&g, i);
            jit_emit_push_r(&g.e, JIT_RAX);
            loop_emit_release_locals(&g, param_count);
            loop_emit_writeback(&g, param_count);
            jit_emit_pop_r(&g.e, JIT_RAX);
            jit_emit_store_r(&g.e, JIT_RBX, JIT_RAX);
            jit_emit_mov_imm64(&g.e, JIT_RAX,
                               (uint64_t)(long long)g.ffi_err_line[i]);
            jit_emit_store_r_off(&g.e, JIT_RBX, JIT_RAX, 8);
            jit_emit_mov_imm64(&g.e, JIT_RAX,
                               (uint64_t)(long long)g.ffi_err_col[i]);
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
            jit_emit_push_r(&g.e, JIT_RAX);
            loop_emit_release_locals(&g, param_count);
            jit_emit_pop_r(&g.e, JIT_RAX);
            jit_emit_load_r_off(&g.e, JIT_RCX, JIT_RDI, 8 * param_count);
            jit_emit_store_r_off(&g.e, JIT_RCX, JIT_RAX, 0);
            jit_emit_mov_imm64(&g.e, JIT_RAX, 3);      /* return 3: exit */
            loop_emit_epilogue(&g);
        }
        /* Item 9c (M2): cold blocks for a callee that returned status 1.
           The loop's frame slots are written back first (the VM would have
           written every assignment made before the failing call), then the
           callee's ctx->err is copied into the loop's err out-parameter
           with its own line:column, and status 1 returns. */
        for (int ci = 0; ci < g.call_err_count; ci++) {
            jit_label_bind(&g.e, g.call_err_label[ci]);
            int hi = g.call_err_try[ci];
            if (hi >= 0) {
                /* A1: a callee error caught by an enclosing try block. */
                emit_landing_setup(&g);
                jit_emit_load_r_off(&g.e, JIT_RCX, JIT_RDI, g.ctx_slot);
                jit_emit_load_r_off(&g.e, JIT_RAX, JIT_RCX,
                                    (int)offsetof(BxNativeCtx, err));
                jit_emit_push_r(&g.e, JIT_RAX);
                loop_emit_release_temps(&g);
                jit_emit_pop_r(&g.e, JIT_RAX);
                emit_landing_jump(&g, &g.try_all[hi], 1);
                continue;
            }
            loop_emit_release_locals(&g, param_count);
            loop_emit_writeback(&g, param_count);
            jit_emit_load_r_off(&g.e, JIT_RCX, JIT_RDI, g.ctx_slot);
            for (int off = 0; off < (int)sizeof(JitMathErr); off += 8) {
                jit_emit_load_r_off(&g.e, JIT_RDX, JIT_RCX,
                                    (int)offsetof(BxNativeCtx, err) + off);
                jit_emit_store_r_off(&g.e, JIT_RBX, JIT_RDX, off);
            }
            jit_emit_mov_imm64(&g.e, JIT_RAX, 1);
            jit_emit_jmp_label(&g.e, g.ret_status_label);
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
    l->fn  = (int (*)(void **, JitMathErr *, long long *, BxNativeCtx *))code;
    l->tags = tags;
    l->tag_count = site->op_count;
    l->native_calls = has_native;
    /* Native JIT FFI: keep every foreign function referenced by the
       compiled code alive (dlopen handle, symbol, declared name) for as
       long as the loop code exists. */
    for (int c = 0; c < site->call_count; c++) {
        if (site->calls[c].state != JIT_CALL_FOREIGN) continue;
        if (!site->calls[c].ffi_ptr || l->ffi_count >= JIT_MAX_CALL_SITES) continue;
        ffi_func_retain(site->calls[c].ffi_ptr);
        l->ffi_refs[l->ffi_count++] = site->calls[c].ffi_ptr;
    }
    return l;
}

JitLoop *jit_loop_compile_site(const JitSite *site,
                               const JitMathParam *params, int param_count) {
    return jit_loop_compile_site_calls(site, params, param_count, NULL, NULL);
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
    for (int i = 0; i < l->ffi_count; i++)
        ffi_func_release(l->ffi_refs[i]);
    jitbuf_free(l->buf);
    free(l->tags);
    free(l);
}

/* ── Item 9c (M1): native function-body codegen ────────────────────────
   A JIT_SITE_FUNC specialization uses the loop body statement generator
   (BLOCK / ASSIGN / LETX / IF / EXPR / builtins / conversions / JOP_RET)
   with a function prologue instead of the loop prologue:

     rdi = ctx, rsi = args            (native ABI, see jit_math.h)
     rbx = ctx, rbp = frame base, rdi = frame value array [rsp .. rsp+8*vc)
     [rbp-8] = scratch / saved rsp for emit_preserved_call

   Parameters arrive in the args array (one 64-bit slot per parameter) and
   are copied into frame slots 0..param_count-1; body `letx` locals and
   hidden switch temporaries use the slots after them.  Entry needs no type
   guards: the runner picks the specialization from the actual argument
   types before calling, so there is no deopt path inside native code.
   Every `<~ expr` evaluates its expression and jumps to ret_ok, which
   stores the result bits in rdx and returns status 0 in rax (fast ABI).
   Cold error blocks (the same blocks the loop generator emits) fill
   ctx->err in the shared ctx and return status 1; nothing outside the
   native frame was touched, so the caller raises the VM error at the
   recorded line:col. */
static void func_emit_epilogue(MathGen *g) {
    /* D5: every normal return trims the shared cleanup list back to this
       frame's mark so entries never outlive the frame whose slots they
       point at.  rbx is the shared ctx in function bodies; rcx is scratch
       and the result rides in rax/rdx, which stay untouched. */
    if (g->cleanup_mark_off >= 0) {
        jit_emit_load_r_off(&g->e, JIT_RCX, JIT_RBP,
                            g->cleanup_mark_off - g->frame_size);
        jit_emit_store_r_off(&g->e, JIT_RBX, JIT_RCX,
                             (int)offsetof(BxNativeCtx, cleanup_count));
    }
    jit_emit_mov_rr(&g->e, JIT_RSP, JIT_RBP);
    for (int ri = g->nregs - 1; ri >= 0; ri--)
        jit_emit_pop_r(&g->e, jit_alloc_regs[ri]);
    jit_emit_pop_r(&g->e, JIT_RBP);
    jit_emit_pop_r(&g->e, JIT_RBX);
    jit_emit_ret(&g->e);
}

JitFunc *jit_func_compile_site_calls(const JitSite *site,
                                     const JitMathParam *params,
                                     int param_count,
                                     JitCallResolveFn resolve, void *rctx,
                                     int cap_base) {
    if (!site || site->kind != JIT_SITE_FUNC) return NULL;
    if (param_count < 0 || param_count > JIT_MAX_PARAMS) return NULL;
    if (cap_base < 0) return NULL;
    if (site->var_count < param_count || site->var_count > JIT_MAX_PARAMS)
        return NULL;
    if (site->op_count == 0 || site->root >= site->op_count) return NULL;
    const JitOp *root = &site->ops[site->root];
    if (root->family != JOP_BLOCK) return NULL;

    /* Item 9c (M2): bodies with call sites also carry the child context
       (64 bytes) and the outgoing argument array (64 bytes) in the frame. */
    int has_calls = 0;
    for (int c = 0; c < site->call_count; c++)
        if (site->calls[c].state == JIT_CALL_NATIVE ||
            site->calls[c].state == JIT_CALL_FOREIGN) has_calls = 1;
    if (has_calls && site->call_count > JIT_MAX_CALL_SITES) return NULL;

    /* Typecheck first: the result type and the owned-NSTR frame needs are
       known before the frame layout is chosen (Gate 4). */
    uint16_t *tags = (uint16_t *)malloc((size_t)site->op_count * sizeof(uint16_t));
    if (!tags) return NULL;
    if (!jit_site_typecheck_ex(site, params, param_count, tags, resolve,
                               rctx)) {
        free(tags);
        return NULL;
    }
    /* Gate 4: the body's own top-level returns decide the result type.
       Only base ops carry them (a JOP_RET inside an inlined callee body
       belongs to that call, not to this function); a mix of str and none
       returns is a str result (a null pointer means none at run time). */
    int ret_type = -1;
    {
        int base = site->base_op_count > 0 ? site->base_op_count
                                           : site->op_count;
        for (int i = 0; i < base; i++) {
            if (site->ops[i].family != JOP_RET) continue;
            int t = jit_tag_type(tags[i]);
            if (ret_type < 0) ret_type = t;
            else if (ret_type != t) {
                int mixed = (ret_type == JIT_MATH_NSTR ||
                             ret_type == JIT_MATH_NONE) &&
                            (t == JIT_MATH_NSTR || t == JIT_MATH_NONE);
                if (!mixed) { ret_type = -1; break; }
                ret_type = JIT_MATH_NSTR;
            }
        }
    }
    if (ret_type != JIT_MATH_INT && ret_type != JIT_MATH_FLOAT &&
        ret_type != JIT_MATH_BOOL && ret_type != JIT_MATH_NSTR &&
        ret_type != JIT_MATH_NONE) {
        free(tags);
        return NULL;
    }
    /* Gate 4: str-returning foreign calls and (P3) string concats are the
       owned NSTR expressions; two scratch slots stage owned comparison /
       length / truthiness operands and the result slot carries an NSTR
       return to the exit sweep. */
    int has_owned_nstr = 0;
    for (int i = 0; i < site->op_count; i++) {
        const JitOp *o = &site->ops[i];
        if (o->family == JOP_ARITH && o->subop == JAR_ADD &&
            jit_tag_type(tags[i]) == JIT_TY_NSTR) has_owned_nstr = 1;
        if (o->family != JOP_CALL || o->a >= site->call_count) continue;
        const JitCall *c = &site->calls[o->a];
        if (c->state == JIT_CALL_FOREIGN && c->ffi_ret_type == FFI_STR &&
            jit_tag_type(tags[i]) == JIT_TY_NSTR) has_owned_nstr = 1;
    }

    /* Item 9c (M1): frame cap (parameters + locals + prologue scratch, plus
       the call area for M2 bodies); a body that would exceed it stays on
       the VM.  Fast ABI layout: [0, 8*vc) values, saved callee table at
       8*vc, saved capture snapshot at 8*vc+8, outgoing args at 8*vc+16
       (64 bytes), scratch for emit_preserved_call at [rbp-8] = 8*vc+80. */
    int args_bytes = 8;
    if (has_calls) {
        for (int c = 0; c < site->call_count; c++) {
            const JitCall *cc = &site->calls[c];
            int na = (cc->state == JIT_CALL_FOREIGN)
                     ? (int)cc->ffi_argc : (int)cc->argc;
            if (na > JIT_MAX_CALL_ARGS) { free(tags); return NULL; }
            int nb = 8 * na;
            if (cc->state == JIT_CALL_FOREIGN) {
                /* gen_foreign_call_strnone places the ffi_jit_call result
                   slots at base+48 / base+56, so any str/none shape needs
                   the full 64-byte outgoing area whatever its argc. */
                int has_sn = (cc->ffi_ret_type == FFI_STR ||
                              cc->ffi_ret_type == FFI_NONE);
                for (int a = 0; a < (int)cc->argc && a < JIT_MAX_CALL_ARGS; a++)
                    if (cc->ffi_arg_types[a] == FFI_STR) has_sn = 1;
                if (has_sn && nb < 64) nb = 64;
            }
            if (nb > args_bytes) args_bytes = nb;
        }
    }
    /* Item 9c tuning: the outgoing-argument area is sized to the widest call
       instead of a fixed 64 bytes (the [rbp-8] preserved-call scratch stays
       the top 8 bytes).  Smaller frames keep deep recursion in cache. */
    int frame = 8 * site->var_count +
                (has_calls ? (16 + args_bytes + 8) : 16);
    /* A1: try/catch depth slots (only when the ctx call depth is live). */
    int try_depth_base = -1;
    if (has_calls) {
        int ntry = 0;
        for (int i = 0; i < site->op_count; i++)
            if (site->ops[i].family == JOP_TRY) ntry++;
        if (ntry > MAX_TRY_HANDLERS) { free(tags); return NULL; }
        if (ntry > 0) {
            int add = 8 * ntry + 8;
            if (add % 16) add += 8;
            try_depth_base = frame;
            frame += add;
        }
    }
    if (frame > BLOOMX_JIT_FUNC_MAX_FRAME) { free(tags); return NULL; }

    JitBuf *buf = jitbuf_new(8192);
    if (!buf) { free(tags); return NULL; }
    MathGen g;
    memset(&g, 0, sizeof(g));
    g.fst_slot = -1;
    g.site = site;
    g.tags = tags;
    g.params = params;
    /* Codegen uses g.param_count as the frame slot bound (var_count). */
    g.param_count = site->var_count;
    plan_fconst(&g);
    g.loop_top = -1;
    g.loop_done = -1;
    g.deopt_label = -1;
    g.exit_label = -1;
    g.inline_ret_label = -1;
    g.calslot = has_calls ? 8 * site->var_count : -1;
    g.capslot = has_calls ? 8 * site->var_count + 8 : -1;
    g.args_off = has_calls ? 8 * site->var_count + 16 : -1;
    g.slots_slot = -1;
    g.ctx_slot = -1;
    g.otmp_off = -1;
    g.otmp2_off = -1;
    g.cleanup_mark_off = -1;
    g.func_ret_label = -1;
    g.ret_slot = -1;
    /* Float constant shelf: appended above the call/try areas, with 8 bytes
       reserved at the top for the emit_preserved_call scratch ([rbp-8]).
       If it would push the frame past the function cap, skip the shelf and
       keep materializing literals inline. */
    if (g.fconst_n > 0) {
        int add = 8 * g.fconst_n + 8;
        if (frame + add + 8 <= BLOOMX_JIT_FUNC_MAX_FRAME) {
            g.fconst_base = frame;
            frame += add;
        } else {
            g.fconst_n = 0;
        }
    }
    /* Gate 4: owned-NSTR comparison scratch slots and the NSTR result
       slot, appended after the fconst shelf, plus 8 bytes of top padding
       so [rbp-8] stays free for the emit_preserved_call scratch. */
    if (has_owned_nstr || ret_type == JIT_MATH_NSTR) {
        int add = 0;
        if (has_owned_nstr) {
            g.otmp_off  = frame;
            g.otmp2_off = frame + 8;
            add += 16;
        }
        if (ret_type == JIT_MATH_NSTR) {
            g.ret_slot = frame + add;
            add += 8;
        }
        frame += add + 8;
    }
    /* D5: collect every owned NSTR frame slot of this body (local bindings
       and the transient/result slots) and reserve one word for the frame's
       cleanup mark. */
    int cleanup_slots[JIT_MAX_PARAMS + 3];
    int cleanup_n = 0;
    for (int vi = 0; vi < site->var_count && vi < JIT_MAX_PARAMS; vi++) {
        for (int oi = 0; oi < site->op_count; oi++) {
            const JitOp *o = &site->ops[oi];
            if (o->family == JOP_LETX && o->a == vi &&
                jit_tag_type(tags[oi]) == JIT_TY_NSTR) {
                cleanup_slots[cleanup_n++] = 8 * vi;
                break;
            }
        }
    }
    if (g.otmp_off >= 0) {
        cleanup_slots[cleanup_n++] = g.otmp_off;
        cleanup_slots[cleanup_n++] = g.otmp2_off;
    }
    if (g.ret_slot >= 0) cleanup_slots[cleanup_n++] = g.ret_slot;
    if (cleanup_n > 0) {
        g.cleanup_mark_off = frame;
        /* J1a: +8 top pad keeps the mark away from [rbp-8], the
           emit_preserved_call scratch slot (a preserved call there used to
           overwrite the mark and corrupt ctx->cleanup_count). */
        frame += 16;
    }
    g.frame_size = frame;
    g.try_depth_base = try_depth_base;
    g.ret_status_label = -1;
    g.limit_label = -1;
    alloc_local_regs(&g);
    /* Align the frame base to 16 bytes (entry rsp%16==8, then the prologue
       pushes rbx, rbp and nregs hot-local registers) so calls at base stack
       depth are ABI-aligned without per-call realignment. */
    if (((frame + 8 * g.nregs) & 15) != 8) frame += 8;
    if (frame > BLOOMX_JIT_FUNC_MAX_FRAME) {
        jit_emit_free(&g.e);
        jitbuf_free(buf);
        free(tags);
        return NULL;
    }
    g.frame_size = frame;
    jit_emit_init(&g.e, buf);

    int ret_ok = jit_label_new(&g.e);
    if (ret_ok < 0) {
        jit_emit_free(&g.e);
        jitbuf_free(buf);
        free(tags);
        return NULL;
    }
    if (has_calls || g_bx_limit_flag) {
        g.ret_status_label = jit_label_new(&g.e);
        if (g.ret_status_label < 0) {
            jit_emit_free(&g.e);
            jitbuf_free(buf);
            free(tags);
            return NULL;
        }
    }
    if (g_bx_limit_flag) {
        g.limit_label = jit_label_new(&g.e);
        if (g.limit_label < 0) {
            jit_emit_free(&g.e);
            jitbuf_free(buf);
            free(tags);
            return NULL;
        }
    }

    jit_emit_push_r(&g.e, JIT_RBX);
    jit_emit_push_r(&g.e, JIT_RBP);
    for (int ri = 0; ri < g.nregs; ri++)
        jit_emit_push_r(&g.e, jit_alloc_regs[ri]);
    jit_emit_mov_rr(&g.e, JIT_RBP, JIT_RSP);
    if (frame <= 127) jit_emit_sub_rsp(&g.e, frame);
    else              jit_emit_sub_rsp32(&g.e, frame);
    jit_emit_mov_rr(&g.e, JIT_RBX, JIT_RDI);   /* rbx = shared ctx  */
    jit_emit_mov_rr(&g.e, JIT_RDI, JIT_RSP);   /* rdi = frame       */
    /* Fast ABI: rdx = this body's callee table.  Bodies with call sites save
       its edge array pointer in calslot; call sites reload it from there
       (the outgoing-arg area and C helpers clobber rdx).  The capture
       snapshot is read from the shared ctx (ctx->captures, offset 48), so
       rcx needs no save slot or call-site pass-through. */
    if (has_calls) {
        jit_emit_load_r_off(&g.e, JIT_RAX, JIT_RDX,
                            (int)offsetof(BxFuncCallTable, edges));
        jit_emit_store_r_off(&g.e, JIT_RDI, JIT_RAX, g.calslot);
    }
    /* Gate 4: owned NSTR locals and the str/none result/temp slots start
       as NULL so every exit sweep and catch landing can release them
       safely even before a letx/return has run (NULL means none). */
    int zero_needed = (g.otmp_off >= 0 || g.ret_slot >= 0);
    for (int i = 0; i < site->var_count && !zero_needed; i++)
        if (jit_site_var_is_local(site, i)) zero_needed = 1;
    if (zero_needed) {
        jit_emit_xor_rr(&g.e, JIT_RAX, JIT_RAX);
        for (int i = 0; i < site->var_count; i++)
            if (jit_site_var_is_local(site, i))
                jit_emit_store_r_off(&g.e, JIT_RDI, JIT_RAX, 8 * i);
        if (g.otmp_off >= 0) {
            jit_emit_store_r_off(&g.e, JIT_RDI, JIT_RAX, g.otmp_off);
            jit_emit_store_r_off(&g.e, JIT_RDI, JIT_RAX, g.otmp2_off);
        }
        if (g.ret_slot >= 0)
            jit_emit_store_r_off(&g.e, JIT_RDI, JIT_RAX, g.ret_slot);
    }
    emit_fconst_init(&g);
    if (g_bx_limit_flag)
        emit_ckpt(&g.e, g.limit_label);
    /* D5: register this frame's owned NSTR slots with the shared ctx so an
       abort longjmp out of native code can release them.  rsi (args) is
       preserved; rdi is restored to the frame base afterwards.  Two pushes
       keep rsp 16-byte aligned for the call. */
    if (g.cleanup_mark_off >= 0 && !g.failed && !g.e.overflow) {
        jit_emit_push_r(&g.e, JIT_RSI);
        jit_emit_push_r(&g.e, JIT_RSI);
        for (int k = 0; k < cleanup_n; k++) {
            jit_emit_mov_rr(&g.e, JIT_RDI, JIT_RBX);
            jit_emit_lea_rbp(&g.e, JIT_RSI, cleanup_slots[k] - g.frame_size);
            jit_emit_call_abs(&g.e, (void *)(uintptr_t)bx_jit_cleanup_add);
            if (k == 0) {
                jit_emit_lea_rbp(&g.e, JIT_RCX,
                                 g.cleanup_mark_off - g.frame_size);
                jit_emit_store_r_off(&g.e, JIT_RCX, JIT_RAX, 0);
            }
        }
        jit_emit_lea_rbp(&g.e, JIT_RDI, -g.frame_size);
        jit_emit_pop_r(&g.e, JIT_RSI);
        jit_emit_pop_r(&g.e, JIT_RSI);
    }
    /* Item 9c (M4): real parameters come from the args array (rsi); captured
       scalars come from this body's slice of the capture snapshot
       (captures[cap_base + ordinal], ordinal = order among the site's
       captured variables, snapshot pointer from ctx->captures).  `letx`
       locals start uninitialized in the frame (their JOP_LETX always runs
       before any use).  A register-allocated parameter is loaded straight
       into its callee-saved hot-local register (its frame slot is never
       read or written by the body). */
    int cap_ord = 0;
    int n_caps = 0;
    for (int i = 0; i < site->var_count; i++)
        if (!jit_site_var_is_local(site, i) &&
            jit_site_var_is_captured(site, i)) n_caps++;
    if (n_caps > 0)
        jit_emit_load_r_off(&g.e, JIT_RCX, JIT_RBX,
                            (int)offsetof(BxNativeCtx, captures));
    for (int i = 0; i < site->var_count; i++) {
        if (jit_site_var_is_local(site, i)) continue;
        if (jit_site_var_is_captured(site, i)) {
            jit_emit_load_r_off(&g.e, JIT_RAX, JIT_RCX,
                                8 * (cap_base + cap_ord));
            jit_emit_store_r_off(&g.e, JIT_RDI, JIT_RAX, 8 * i);
            cap_ord++;
        } else if (i < param_count) {
            if (i < JIT_MAX_PARAMS && g.var_reg[i] >= 0) {
                jit_emit_load_r_off(&g.e, (JitReg)g.var_reg[i], JIT_RSI, 8 * i);
            } else {
                jit_emit_load_r_off(&g.e, JIT_RAX, JIT_RSI, 8 * i);
                jit_emit_store_r_off(&g.e, JIT_RDI, JIT_RAX, 8 * i);
            }
        }
    }
    emit_reload_fregs(&g, JIT_RDI);

    /* Every JOP_RET jumps to ret_ok with the value in rax (int/bool) or
       xmm0 (float); an NSTR/NONE return stores its value in ret_slot
       first (Gate 4).  The body's last top-level statement is a return. */
    g.inline_ret_label = ret_ok;
    g.func_ret_label = ret_ok;
    loop_gen_stmt(&g, site->root);

    if (!g.failed && !g.e.overflow) {
        jit_label_bind(&g.e, ret_ok);
        /* Gate 4: compute the result bits into rax first, then release
           every owned NSTR local (releasing may call C and clobbers
           rax/rcx/rdx), then place the result in rdx as the fast-ABI bits.
           An NSTR result is already owned/retained in ret_slot by the
           return; NONE has no payload. */
        if (!release_would_emit(&g, site->var_count)) {
            /* No owned locals/temps to release: result bits go straight to
               rdx (no stack round trip). */
            if (ret_type == JIT_MATH_FLOAT)
                jit_emit_movq_gpr_xmm(&g.e, JIT_RDX, JIT_XMM0);
            else if (ret_type == JIT_MATH_NSTR)
                jit_emit_load_r_off(&g.e, JIT_RDX, JIT_RDI, g.ret_slot);
            else if (ret_type == JIT_MATH_NONE)
                jit_emit_xor_rr(&g.e, JIT_RDX, JIT_RDX);
            else
                jit_emit_mov_rr(&g.e, JIT_RDX, JIT_RAX);
            jit_emit_xor_rr(&g.e, JIT_RAX, JIT_RAX);   /* status 0: ok */
        } else {
            if (ret_type == JIT_MATH_FLOAT)
                jit_emit_movq_gpr_xmm(&g.e, JIT_RAX, JIT_XMM0);
            else if (ret_type == JIT_MATH_NSTR)
                jit_emit_load_r_off(&g.e, JIT_RAX, JIT_RDI, g.ret_slot);
            else if (ret_type == JIT_MATH_NONE)
                jit_emit_xor_rr(&g.e, JIT_RAX, JIT_RAX);
            jit_emit_push_r(&g.e, JIT_RAX);
            loop_emit_release_locals(&g, site->var_count);
            jit_emit_pop_r(&g.e, JIT_RDX);
            jit_emit_xor_rr(&g.e, JIT_RAX, JIT_RAX);   /* status 0: ok */
        }
        func_emit_epilogue(&g);
        if (g.limit_label >= 0) {
            /* P1 time limit fired at a checkpoint inside the body: status 4
               unwinds through ret_status_label, which releases owned locals
               before the epilogue (uncatchable: try handlers only catch 1). */
            jit_label_bind(&g.e, g.limit_label);
            jit_emit_mov_imm64(&g.e, JIT_RAX, 4);
            jit_emit_jmp_label(&g.e, g.ret_status_label);
        }
        if (has_calls || g_bx_limit_flag) {
            /* Item 9c (M2): a propagated status (1 = callee error with
               ctx->err already copied, 3 = callee exit with exit_code
               copied) returns with rax as the status.  The callee's path
               bypasses ret_ok, so release owned locals before the
               epilogue (Gate 4). */
            jit_label_bind(&g.e, g.ret_status_label);
            if (release_would_emit(&g, site->var_count)) {
                jit_emit_push_r(&g.e, JIT_RAX);
                loop_emit_release_locals(&g, site->var_count);
                jit_emit_pop_r(&g.e, JIT_RAX);
            }
            func_emit_epilogue(&g);
        }
        /* Static error blocks: ctx->err = { msg, line, col }, status 1. */
        for (int i = 0; i < g.err_count; i++) {
            jit_label_bind(&g.e, g.err_label[i]);
            int hi = g.err_try[i];
            if (hi >= 0) {
                /* A1: caught by an enclosing try block.  Only transient
                   owned compare operands are released; live locals stay. */
                emit_landing_setup(&g);
                jit_emit_mov_imm64(&g.e, JIT_RAX, (uint64_t)(uintptr_t)g.err_msg[i]);
                jit_emit_push_r(&g.e, JIT_RAX);
                loop_emit_release_temps(&g);
                jit_emit_pop_r(&g.e, JIT_RAX);
                emit_landing_jump(&g, &g.try_all[hi], 1);
                continue;
            }
            jit_emit_mov_imm64(&g.e, JIT_RAX, (uint64_t)(uintptr_t)g.err_msg[i]);
            jit_emit_push_r(&g.e, JIT_RAX);
            loop_emit_release_locals(&g, site->var_count);
            jit_emit_pop_r(&g.e, JIT_RAX);
            jit_emit_store_r_off(&g.e, JIT_RBX, JIT_RAX,
                                 (int)offsetof(BxNativeCtx, err));
            jit_emit_mov_imm64(&g.e, JIT_RAX, (uint64_t)(long long)g.err_line[i]);
            jit_emit_store_r_off(&g.e, JIT_RBX, JIT_RAX,
                                 (int)(offsetof(BxNativeCtx, err) +
                                       offsetof(JitMathErr, line)));
            jit_emit_mov_imm64(&g.e, JIT_RAX, (uint64_t)(long long)g.err_col[i]);
            jit_emit_store_r_off(&g.e, JIT_RBX, JIT_RAX,
                                 (int)(offsetof(BxNativeCtx, err) +
                                       offsetof(JitMathErr, col)));
            jit_emit_mov_imm64(&g.e, JIT_RAX, 1);      /* status 1: error */
            func_emit_epilogue(&g);
        }
        /* Item 9a dynamic error blocks (negative sqrt), same layout. */
        for (int i = 0; i < g.dyn_count; i++) {
            jit_label_bind(&g.e, g.dyn_label[i]);
            int hi = g.dyn_try[i];
            if (hi >= 0) {
                /* A1: caught by an enclosing try block. */
                emit_preserved_call(&g, dyn_formatter(&g, i));
                emit_landing_setup(&g);
                jit_emit_push_r(&g.e, JIT_RAX);
                loop_emit_release_temps(&g);
                jit_emit_pop_r(&g.e, JIT_RAX);
                emit_landing_jump(&g, &g.try_all[hi], 1);
                continue;
            }
            emit_preserved_call(&g, dyn_formatter(&g, i));
            jit_emit_push_r(&g.e, JIT_RAX);
            loop_emit_release_locals(&g, site->var_count);
            jit_emit_pop_r(&g.e, JIT_RAX);
            jit_emit_store_r_off(&g.e, JIT_RBX, JIT_RAX,
                                 (int)offsetof(BxNativeCtx, err));
            jit_emit_mov_imm64(&g.e, JIT_RAX, (uint64_t)(long long)g.dyn_line[i]);
            jit_emit_store_r_off(&g.e, JIT_RBX, JIT_RAX,
                                 (int)(offsetof(BxNativeCtx, err) +
                                       offsetof(JitMathErr, line)));
            jit_emit_mov_imm64(&g.e, JIT_RAX, (uint64_t)(long long)g.dyn_col[i]);
            jit_emit_store_r_off(&g.e, JIT_RBX, JIT_RAX,
                                 (int)(offsetof(BxNativeCtx, err) +
                                       offsetof(JitMathErr, col)));
            jit_emit_mov_imm64(&g.e, JIT_RAX, 1);
            func_emit_epilogue(&g);
        }
        /* Native JIT FFI: cold blocks for an int32 argument out of range.
           rax holds the offending value on entry; the block formats the
           exact VM message and either lands in an enclosing catch block or
           fills ctx->err and returns status 1. */
        for (int i = 0; i < g.ffi_err_count; i++) {
            jit_label_bind(&g.e, g.ffi_err_label[i]);
            int hi = g.ffi_err_try[i];
            jit_emit_mov_rr(&g.e, JIT_RDX, JIT_RAX);   /* value -> rdx */
            emit_ffi_message(&g, i);
            if (hi >= 0) {
                emit_landing_setup(&g);
                jit_emit_push_r(&g.e, JIT_RAX);
                loop_emit_release_temps(&g);
                jit_emit_pop_r(&g.e, JIT_RAX);
                emit_landing_jump(&g, &g.try_all[hi], 1);
                continue;
            }
            jit_emit_push_r(&g.e, JIT_RAX);
            loop_emit_release_locals(&g, site->var_count);
            jit_emit_pop_r(&g.e, JIT_RAX);
            jit_emit_store_r_off(&g.e, JIT_RBX, JIT_RAX,
                                 (int)offsetof(BxNativeCtx, err));
            jit_emit_mov_imm64(&g.e, JIT_RAX,
                               (uint64_t)(long long)g.ffi_err_line[i]);
            jit_emit_store_r_off(&g.e, JIT_RBX, JIT_RAX,
                                 (int)(offsetof(BxNativeCtx, err) +
                                       offsetof(JitMathErr, line)));
            jit_emit_mov_imm64(&g.e, JIT_RAX,
                               (uint64_t)(long long)g.ffi_err_col[i]);
            jit_emit_store_r_off(&g.e, JIT_RBX, JIT_RAX,
                                 (int)(offsetof(BxNativeCtx, err) +
                                       offsetof(JitMathErr, col)));
            jit_emit_mov_imm64(&g.e, JIT_RAX, 1);      /* status 1: error */
            func_emit_epilogue(&g);
        }
        /* Item 9c (M3): cold exit stub for `exit(code)` / `</>` inside
           the body (including inside loops).  rax holds the int exit code;
           store it in ctx->exit_code and return status 3 so the runner
           calls exit(code) right away, exactly like the VM's OP_EXIT (no
           result store, not catchable).  A code expression that raises its
           own error takes its normal cold error path first. */
        if (g.exit_label >= 0) {
            jit_label_bind(&g.e, g.exit_label);
            jit_emit_push_r(&g.e, JIT_RAX);
            loop_emit_release_locals(&g, site->var_count);
            jit_emit_pop_r(&g.e, JIT_RAX);
            jit_emit_store_r_off(&g.e, JIT_RBX, JIT_RAX,
                                 (int)offsetof(BxNativeCtx, exit_code));
            jit_emit_mov_imm64(&g.e, JIT_RAX, 3);      /* status 3: exit */
            func_emit_epilogue(&g);
        }
        /* A1: cold blocks for a native call inside a try block.  rax holds
           the call status: 3 (exit) unwinds unchanged through
           ret_status_label; 1 (callee error, message in ctx->err) lands in
           the catch block with the shared depth restored. */
        for (int ci = 0; ci < g.func_call_err_count; ci++) {
            jit_label_bind(&g.e, g.func_call_err_label[ci]);
            jit_emit_cmp_imm8(&g.e, JIT_RAX, 1);
            jit_emit_jcc_label(&g.e, JIT_CC_NE, g.ret_status_label);
            emit_landing_setup(&g);
            jit_emit_load_r_off(&g.e, JIT_RAX, JIT_RBX,
                                (int)offsetof(BxNativeCtx, err));
            jit_emit_push_r(&g.e, JIT_RAX);
            loop_emit_release_temps(&g);
            jit_emit_pop_r(&g.e, JIT_RAX);
            emit_landing_jump(&g, &g.try_all[g.func_call_err_try[ci]], 1);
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
    JitFunc *f = (JitFunc *)calloc(1, sizeof(JitFunc));
    if (!f) { jitbuf_free(buf); free(tags); return NULL; }
    f->buf = buf;
    f->fn  = (BxNativeFn)code;
    f->tags = tags;
    f->tag_count = site->op_count;
    f->ret_type = ret_type;
    f->refs = 1;                        /* the creator's reference (M2) */
    /* Native JIT FFI: keep every foreign function referenced by the
       compiled body alive (dlopen handle, symbol, declared name) for as
       long as this JitFunc exists. */
    for (int c = 0; c < site->call_count; c++) {
        if (site->calls[c].state != JIT_CALL_FOREIGN) continue;
        if (!site->calls[c].ffi_ptr || f->ffi_count >= JIT_MAX_CALL_SITES) continue;
        ffi_func_retain(site->calls[c].ffi_ptr);
        f->ffi_refs[f->ffi_count++] = site->calls[c].ffi_ptr;
    }
    return f;
}

JitFunc *jit_func_compile_site(const JitSite *site,
                               const JitMathParam *params, int param_count) {
    return jit_func_compile_site_calls(site, params, param_count, NULL, NULL, 0);
}

/* Item 9c (M2): the runner's spec cache and every call-graph node hold a
   reference; the code is freed with the last one. */
void jit_func_ref(JitFunc *f) {
    if (f) f->refs++;
}

void jit_func_unref(JitFunc *f) {
    if (!f) return;
    if (--f->refs > 0) return;
    jit_func_free(f);
}

void jit_func_free(JitFunc *f) {
    if (!f) return;
    for (int i = 0; i < f->ffi_count; i++)
        ffi_func_release(f->ffi_refs[i]);
    jitbuf_free(f->buf);
    free(f->tags);
    free(f);
}
