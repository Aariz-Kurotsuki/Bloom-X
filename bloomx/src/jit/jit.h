/*
 * bloomx/jit/jit.h — Phase 1 of the native-code JIT (docs/archive/jit/JIT_PLAN.md).
 *
 * Two independent pieces, both free of VM dependencies so they can be
 * unit-tested on their own:
 *
 *   - JitBuf: an mmap'd code buffer with W^X protection.  Pages are RW while
 *     code is emitted and switched to RX before the code runs; they are
 *     never writable and executable at the same time.
 *   - JitEmitter: a tiny x86-64 encoder (mov / add / inc / cmp / jcc / jmp /
 *     call / ret) plus labels resolved through a small relocation list.
 *
 * Later phases emit BloomX semantics on top of this layer and call C runtime
 * helpers using the SysV x86-64 calling convention.
 */

#ifndef BLOOMX_JIT_H
#define BLOOMX_JIT_H

#include <stddef.h>
#include <stdint.h>

/* ── Code buffer (W^X) ─────────────────────────────────────────────────────── */

typedef struct JitBuf JitBuf;

JitBuf *jitbuf_new(size_t capacity);            /* NULL on failure */
void    jitbuf_free(JitBuf *b);

unsigned char *jitbuf_data(JitBuf *b);
size_t         jitbuf_len(JitBuf *b);
size_t         jitbuf_capacity(JitBuf *b);
int            jitbuf_truncate(JitBuf *b, size_t len);

/* Append bytes while the buffer is writable.  Returns the start of the
   appended range, or NULL if the buffer could not be grown. */
unsigned char *jitbuf_append(JitBuf *b, const void *src, size_t n);

/* Overwrite already-emitted bytes (used for rel32 relocations). */
int jitbuf_write(JitBuf *b, size_t off, const void *src, size_t n);

/* Switch the pages to RX (executable, not writable) and return the entry
   address; NULL on failure. */
void *jitbuf_finalize(JitBuf *b);

/* Toggle RW (1) / RX (0) for late patching.  Never RWX. */
int jitbuf_set_writable(JitBuf *b, int writable);

/* 1 when the pages are currently RX. */
int jitbuf_is_executable(const JitBuf *b);

/* Native offset → BloomX source line map (entries sorted by offset). */
#define JIT_LINE_MAX 256
void jitbuf_add_line(JitBuf *b, size_t native_off, int line);
int  jitbuf_line_for(const JitBuf *b, size_t native_off);   /* -1 if none */

/* ── x86-64 emitter ────────────────────────────────────────────────────────── */

/* Classic registers plus the callee-saved r12-r15 (A5: register-allocated
   locals).  The math codegen only uses the low registers as scratch; the
   high registers are loaded/stored with REX.R/REX.B in the emitters that
   accept them (mov/load/store/push/pop and the arithmetic helpers). */
typedef enum {
    JIT_RAX = 0, JIT_RCX = 1, JIT_RDX = 2, JIT_RBX = 3,
    JIT_RSP = 4, JIT_RBP = 5, JIT_RSI = 6, JIT_RDI = 7,
    JIT_R8 = 8, JIT_R9 = 9, JIT_R10 = 10, JIT_R11 = 11,
    JIT_R12 = 12, JIT_R13 = 13, JIT_R14 = 14, JIT_R15 = 15
} JitReg;

/* x86 condition codes for jit_emit_jcc_label. */
typedef enum {
    JIT_CC_O  = 0x0, JIT_CC_NO = 0x1,
    JIT_CC_B  = 0x2, JIT_CC_AE = 0x3,
    JIT_CC_E  = 0x4, JIT_CC_NE = 0x5,
    JIT_CC_L  = 0xC, JIT_CC_GE = 0xD,
    JIT_CC_LE = 0xE, JIT_CC_G  = 0xF,
    JIT_CC_S  = 0x8,                    /* sign set (after dec [mem])      */
    JIT_CC_P  = 0xA, JIT_CC_NP = 0xB,  /* parity set / clear (unordered for ucomisd) */
    JIT_CC_A  = 0x7, JIT_CC_BE = 0x6   /* unsigned above / below-or-equal (ucomisd) */
} JitCond;

/* XMM registers used for floating-point math.  xmm0-xmm2 are the scratch
   registers of the expression codegen; xmm3-xmm15 are the caller-saved
   registers the hot-local float allocator may assign to variables (the
   whole allocated set is spilled around every C/FFI/JIT call). */
typedef enum {
    JIT_XMM0 = 0, JIT_XMM1 = 1, JIT_XMM2 = 2, JIT_XMM3 = 3, JIT_XMM4 = 4,
    JIT_XMM5 = 5, JIT_XMM6 = 6, JIT_XMM7 = 7, JIT_XMM8 = 8, JIT_XMM9 = 9,
    JIT_XMM10 = 10, JIT_XMM11 = 11, JIT_XMM12 = 12, JIT_XMM13 = 13,
    JIT_XMM14 = 14, JIT_XMM15 = 15
} JitXmm;

typedef struct JitEmitter {
    JitBuf *buf;
    int     overflow;      /* set when an emit or label allocation failed */

    /* Forward-jump relocation list. */
    struct JitPatch { size_t at; int label; } *patches;
    int     patch_count, patch_cap;

    /* label id → native offset (SIZE_MAX while unbound). */
    size_t *label_pos;
    int     label_count, label_cap;
} JitEmitter;

void jit_emit_init(JitEmitter *e, JitBuf *b);
void jit_emit_free(JitEmitter *e);

/* Labels: allocate a forward label, bind it at the current offset (resolving
   all pending jumps to it), or query whether it is bound. */
int  jit_label_new(JitEmitter *e);
int  jit_label_bind(JitEmitter *e, int label);
int  jit_label_bound(JitEmitter *e, int label, size_t *pos);

/* Instructions. */
void jit_emit_mov_imm64(JitEmitter *e, JitReg reg, uint64_t v);
void jit_emit_xor_rr(JitEmitter *e, JitReg dst, JitReg src);    /* dst ^= src */
void jit_emit_add_rr(JitEmitter *e, JitReg dst, JitReg src);    /* dst += src */
void jit_emit_inc_r(JitEmitter *e, JitReg reg);
void jit_emit_cmp_rr(JitEmitter *e, JitReg lhs, JitReg rhs);    /* flags = lhs - rhs */
void jit_emit_sub_rsp(JitEmitter *e, int bytes);                /* 0..127  */
void jit_emit_add_rsp(JitEmitter *e, int bytes);                /* 0..127  */
void jit_emit_call_abs(JitEmitter *e, void *fn);                /* clobbers rax */
/* Item 9c (M2): call through a register (native function-body calls). */
void jit_emit_call_r(JitEmitter *e, JitReg reg);                /* call reg */
void jit_emit_dec_r(JitEmitter *e, JitReg reg);                 /* dec r64  */
/* Fast native call ABI (9c follow-up): in-place depth bookkeeping. */
void jit_emit_inc_mem(JitEmitter *e, JitReg base, int off);     /* inc qword [base+off] */
void jit_emit_dec_mem(JitEmitter *e, JitReg base, int off);     /* dec qword [base+off] */
void jit_emit_lea_rbp(JitEmitter *e, JitReg dst, int off);      /* lea dst, [rbp + off] (int32) */
void jit_emit_ret(JitEmitter *e);
int  jit_emit_jmp_label(JitEmitter *e, int label);
int  jit_emit_jcc_label(JitEmitter *e, JitCond cc, int label);
/* P1 sandbox checkpoints: cmp byte ptr [base], imm8 (flags only). */
void jit_emit_cmp_mem8_imm8(JitEmitter *e, JitReg base, int imm8);

/* Integer helpers used by the math compiler. */
void jit_emit_push_r(JitEmitter *e, JitReg reg);
void jit_emit_pop_r(JitEmitter *e, JitReg reg);
void jit_emit_mov_rr(JitEmitter *e, JitReg dst, JitReg src);
void jit_emit_mov_r32_rr(JitEmitter *e, JitReg dst, JitReg src); /* mov dst32, src32 (zero-extends) */
void jit_emit_shr_imm8(JitEmitter *e, JitReg reg, int imm8);    /* shr r64, imm8 */
void jit_emit_sub_rr(JitEmitter *e, JitReg dst, JitReg src);
void jit_emit_imul_rr(JitEmitter *e, JitReg dst, JitReg src);
void jit_emit_neg_r(JitEmitter *e, JitReg reg);
void jit_emit_test_rr(JitEmitter *e, JitReg reg);
void jit_emit_cqo(JitEmitter *e);
void jit_emit_idiv_r(JitEmitter *e, JitReg reg);
void jit_emit_cmp_imm8(JitEmitter *e, JitReg reg, int imm8);
void jit_emit_add_imm32(JitEmitter *e, JitReg reg, int imm);   /* reg += sign-extended imm32 */
void jit_emit_sub_imm32(JitEmitter *e, JitReg reg, int imm);   /* reg -= sign-extended imm32 */
void jit_emit_cmp_imm32(JitEmitter *e, JitReg reg, int imm);   /* flags = reg - sign-extended imm32 */
void jit_emit_imul_imm32(JitEmitter *e, JitReg dst, JitReg src, int imm); /* dst = src * imm (sets OF) */
void jit_emit_cmp_r_mem(JitEmitter *e, JitReg reg, JitReg base, int off); /* flags = reg - [base+off] */
void jit_emit_and_rr(JitEmitter *e, JitReg dst, JitReg src);    /* dst &= src */
/* Item 9a: align rsp down to a 16-byte boundary (and rsp, imm8). */
void jit_emit_and_rsp_imm8(JitEmitter *e, int imm8);
/* Item 9a: rbp-relative frame scratch, always disp8 (off -128..127). */
void jit_emit_load_rbp_disp8(JitEmitter *e, JitReg dst, int off);
void jit_emit_store_rbp_disp8(JitEmitter *e, JitReg src, int off);
void jit_emit_store_r(JitEmitter *e, JitReg base, JitReg src);   /* mov [base], src */
void jit_emit_store_r32(JitEmitter *e, JitReg base, JitReg src);  /* mov dword [base], src32 */
void jit_emit_store_imm32(JitEmitter *e, JitReg base, int32_t imm); /* mov dword [base], imm32 */
void jit_emit_load_r_off(JitEmitter *e, JitReg dst, JitReg base, int off);  /* mov dst, [base+off] */
void jit_emit_load_r32_off(JitEmitter *e, JitReg dst, JitReg base, int off); /* mov dst32, [base+off] */
void jit_emit_load_u8_off(JitEmitter *e, JitReg dst, JitReg base, int off); /* movzx dst32, byte [base+off] */
void jit_emit_sub_rsp32(JitEmitter *e, int bytes);              /* sub rsp, imm32 */
void jit_emit_store_r_off(JitEmitter *e, JitReg base, JitReg src, int off); /* mov [base+off], src */
void jit_emit_movsd_load_off(JitEmitter *e, JitXmm xmm, JitReg base, int off); /* movsd xmm, [base+off] */
void jit_emit_movsd_store_off(JitEmitter *e, JitReg base, JitXmm xmm, int off); /* movsd [base+off], xmm */

/* SSE2 scalar double helpers. */
void jit_emit_movq_xmm_gpr(JitEmitter *e, JitXmm xmm, JitReg gpr); /* xmm <- gpr bits */
void jit_emit_movq_gpr_xmm(JitEmitter *e, JitReg gpr, JitXmm xmm); /* gpr <- xmm bits */
void jit_emit_cvtsi2sd(JitEmitter *e, JitXmm xmm, JitReg gpr);     /* xmm <- (double)gpr */
void jit_emit_cvtsd2ss(JitEmitter *e, JitXmm dst, JitXmm src);     /* dst.low32 <- (float)src */
void jit_emit_cvtss2sd(JitEmitter *e, JitXmm dst, JitXmm src);     /* dst <- (double)src.low32 */
void jit_emit_movsd_xmm_xmm(JitEmitter *e, JitXmm dst, JitXmm src);
void jit_emit_movsd_store_rsp(JitEmitter *e, JitXmm xmm);          /* [rsp] <- xmm   */
void jit_emit_movsd_load_rsp(JitEmitter *e, JitXmm xmm);           /* xmm <- [rsp]   */
void jit_emit_addsd(JitEmitter *e, JitXmm dst, JitXmm src);
void jit_emit_subsd(JitEmitter *e, JitXmm dst, JitXmm src);
void jit_emit_mulsd(JitEmitter *e, JitXmm dst, JitXmm src);
void jit_emit_divsd(JitEmitter *e, JitXmm dst, JitXmm src);
/* dst op= [base + off] (base must not be rsp/rbp/r12/r13; off int32) */
void jit_emit_addsd_mem(JitEmitter *e, JitXmm dst, JitReg base, int off);
void jit_emit_subsd_mem(JitEmitter *e, JitXmm dst, JitReg base, int off);
void jit_emit_mulsd_mem(JitEmitter *e, JitXmm dst, JitReg base, int off);
void jit_emit_ucomisd(JitEmitter *e, JitXmm a, JitXmm b);
void jit_emit_xorpd(JitEmitter *e, JitXmm dst, JitXmm src);
void jit_emit_sqrtsd(JitEmitter *e, JitXmm dst, JitXmm src);       /* dst = sqrt(src) */

/* Comparison helpers (low registers only): setcc r8, movzx r32 <- r8,
   8-bit and/or on al/cl and 32-bit and/or on eax/ecx, cvttsd2si r64 <- xmm. */
void jit_emit_setcc(JitEmitter *e, JitCond cc, JitReg dst);
void jit_emit_movzx_r8(JitEmitter *e, JitReg dst, JitReg src);
void jit_emit_and8_rr(JitEmitter *e, JitReg dst, JitReg src);
void jit_emit_or8_rr(JitEmitter *e, JitReg dst, JitReg src);
void jit_emit_cvttsd2si(JitEmitter *e, JitReg dst, JitXmm src);
void jit_emit_movsxd(JitEmitter *e, JitReg dst, JitReg src);       /* sign-extend r32 -> r64 */

#endif /* BLOOMX_JIT_H */
