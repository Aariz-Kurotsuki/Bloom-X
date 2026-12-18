/*
 * bloomx/jit/jit.h — Phase 1 of the native-code JIT (docs/JIT_PLAN.md).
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

/* Classic 8 registers (no REX.B extension yet — enough for Phase 1). */
typedef enum {
    JIT_RAX = 0, JIT_RCX = 1, JIT_RDX = 2, JIT_RBX = 3,
    JIT_RSP = 4, JIT_RBP = 5, JIT_RSI = 6, JIT_RDI = 7
} JitReg;

/* x86 condition codes for jit_emit_jcc_label. */
typedef enum {
    JIT_CC_O  = 0x0, JIT_CC_NO = 0x1,
    JIT_CC_B  = 0x2, JIT_CC_AE = 0x3,
    JIT_CC_E  = 0x4, JIT_CC_NE = 0x5,
    JIT_CC_L  = 0xC, JIT_CC_GE = 0xD,
    JIT_CC_LE = 0xE, JIT_CC_G  = 0xF,
    JIT_CC_P  = 0xA, JIT_CC_NP = 0xB,  /* parity set / clear (unordered for ucomisd) */
    JIT_CC_A  = 0x7, JIT_CC_BE = 0x6   /* unsigned above / below-or-equal (ucomisd) */
} JitCond;

/* XMM registers used for floating-point math (JIT_XMM0..JIT_XMM2). */
typedef enum { JIT_XMM0 = 0, JIT_XMM1 = 1, JIT_XMM2 = 2 } JitXmm;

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
void jit_emit_ret(JitEmitter *e);
int  jit_emit_jmp_label(JitEmitter *e, int label);
int  jit_emit_jcc_label(JitEmitter *e, JitCond cc, int label);

/* Integer helpers used by the math compiler. */
void jit_emit_push_r(JitEmitter *e, JitReg reg);
void jit_emit_pop_r(JitEmitter *e, JitReg reg);
void jit_emit_mov_rr(JitEmitter *e, JitReg dst, JitReg src);
void jit_emit_sub_rr(JitEmitter *e, JitReg dst, JitReg src);
void jit_emit_imul_rr(JitEmitter *e, JitReg dst, JitReg src);
void jit_emit_neg_r(JitEmitter *e, JitReg reg);
void jit_emit_test_rr(JitEmitter *e, JitReg reg);
void jit_emit_cqo(JitEmitter *e);
void jit_emit_idiv_r(JitEmitter *e, JitReg reg);
void jit_emit_cmp_imm8(JitEmitter *e, JitReg reg, int imm8);
void jit_emit_store_r(JitEmitter *e, JitReg base, JitReg src);   /* mov [base], src */
void jit_emit_load_r_off(JitEmitter *e, JitReg dst, JitReg base, int off);  /* mov dst, [base+off] */
void jit_emit_load_r32_off(JitEmitter *e, JitReg dst, JitReg base, int off); /* mov dst32, [base+off] */
void jit_emit_sub_rsp32(JitEmitter *e, int bytes);              /* sub rsp, imm32 */
void jit_emit_store_r_off(JitEmitter *e, JitReg base, JitReg src, int off); /* mov [base+off], src */
void jit_emit_movsd_load_off(JitEmitter *e, JitXmm xmm, JitReg base, int off); /* movsd xmm, [base+off] */

/* SSE2 scalar double helpers. */
void jit_emit_movq_xmm_gpr(JitEmitter *e, JitXmm xmm, JitReg gpr); /* xmm <- gpr bits */
void jit_emit_movq_gpr_xmm(JitEmitter *e, JitReg gpr, JitXmm xmm); /* gpr <- xmm bits */
void jit_emit_cvtsi2sd(JitEmitter *e, JitXmm xmm, JitReg gpr);     /* xmm <- (double)gpr */
void jit_emit_movsd_xmm_xmm(JitEmitter *e, JitXmm dst, JitXmm src);
void jit_emit_movsd_store_rsp(JitEmitter *e, JitXmm xmm);          /* [rsp] <- xmm   */
void jit_emit_movsd_load_rsp(JitEmitter *e, JitXmm xmm);           /* xmm <- [rsp]   */
void jit_emit_addsd(JitEmitter *e, JitXmm dst, JitXmm src);
void jit_emit_subsd(JitEmitter *e, JitXmm dst, JitXmm src);
void jit_emit_mulsd(JitEmitter *e, JitXmm dst, JitXmm src);
void jit_emit_divsd(JitEmitter *e, JitXmm dst, JitXmm src);
void jit_emit_ucomisd(JitEmitter *e, JitXmm a, JitXmm b);
void jit_emit_xorpd(JitEmitter *e, JitXmm dst, JitXmm src);

/* Comparison helpers (low registers only): setcc r8, movzx r32 <- r8,
   8-bit and/or on al/cl and 32-bit and/or on eax/ecx, cvttsd2si r64 <- xmm. */
void jit_emit_setcc(JitEmitter *e, JitCond cc, JitReg dst);
void jit_emit_movzx_r8(JitEmitter *e, JitReg dst, JitReg src);
void jit_emit_and8_rr(JitEmitter *e, JitReg dst, JitReg src);
void jit_emit_or8_rr(JitEmitter *e, JitReg dst, JitReg src);
void jit_emit_cvttsd2si(JitEmitter *e, JitReg dst, JitXmm src);

#endif /* BLOOMX_JIT_H */
