/* sjit/sjit_x64.h — small x86-64 encoder for SJIT (Stage 1).
 *
 * SJIT emits its own machine code into a growable buffer and then copies it
 * into the JIT's W^X JitBuf (jit.h) for execution.  Registers use the JitReg
 * numbering from jit.h, and generated functions follow the SysV x86-64 ABI:
 * integer/pointer arguments in rdi, rsi, rdx, rcx; result in rax; callee-saved
 * registers rbx, r12-r15 hold allocated local values.
 */
#ifndef BLOOMX_SJIT_X64_H
#define BLOOMX_SJIT_X64_H

#include <stddef.h>
#include <stdint.h>
#include "../jit/jit.h"

typedef struct SjitAsm {
    unsigned char *code;
    size_t len, cap;
    struct SjitAsmPatch { size_t at; int label; } *patches;
    int patch_count, patch_cap;
    size_t *label_pos;          /* SIZE_MAX while unbound */
    int label_count, label_cap;
    int overflow;
} SjitAsm;

void sjit_asm_init(SjitAsm *a);
void sjit_asm_free(SjitAsm *a);

int  sjit_asm_label(SjitAsm *a);
int  sjit_asm_bind(SjitAsm *a, int label);

void sjit_asm_mov_imm64(SjitAsm *a, int reg, uint64_t v);
void sjit_asm_mov_imm32(SjitAsm *a, int reg, uint32_t v);
void sjit_asm_mov_rr(SjitAsm *a, int dst, int src);
void sjit_asm_mov_r32(SjitAsm *a, int dst, int src);
/* mov dst64, [base + index*scale + disp]  (index < 0: no index register) */
void sjit_asm_load(SjitAsm *a, int dst, int base, int index, int scale, int32_t disp);
/* mov [base + index*scale + disp], src64 */
void sjit_asm_store(SjitAsm *a, int base, int index, int scale, int32_t disp, int src);
/* mov dst32, [base + index*scale + disp]  (zero-extends to 64 bits) */
void sjit_asm_load32(SjitAsm *a, int dst, int base, int index, int scale, int32_t disp);
/* mov [base + disp], src32 */
void sjit_asm_store32(SjitAsm *a, int base, int32_t disp, int src);
/* movzx dst32, byte [base + index]  (index < 0: [base]) */
void sjit_asm_load_u8(SjitAsm *a, int dst, int base, int index);
void sjit_asm_lea(SjitAsm *a, int dst, int base, int32_t disp);

void sjit_asm_add_rr(SjitAsm *a, int dst, int src);
void sjit_asm_sub_rr(SjitAsm *a, int dst, int src);
void sjit_asm_xor_rr(SjitAsm *a, int dst, int src);
void sjit_asm_and_rr(SjitAsm *a, int dst, int src);
void sjit_asm_or_rr(SjitAsm *a, int dst, int src);
void sjit_asm_cmp_rr(SjitAsm *a, int lhs, int rhs);
void sjit_asm_test_rr(SjitAsm *a, int lhs, int rhs);
void sjit_asm_add_imm8(SjitAsm *a, int reg, int imm);
void sjit_asm_sub_imm8(SjitAsm *a, int reg, int imm);
void sjit_asm_and_imm8(SjitAsm *a, int reg, int imm);
void sjit_asm_or_imm8(SjitAsm *a, int reg, int imm);
void sjit_asm_cmp_imm8(SjitAsm *a, int reg, int imm);
void sjit_asm_inc(SjitAsm *a, int reg);
void sjit_asm_dec(SjitAsm *a, int reg);
void sjit_asm_imul_rr(SjitAsm *a, int dst, int src);  /* signed; sets OF */
void sjit_asm_neg_r(SjitAsm *a, int reg);            /* sets OF on INT64_MIN */
void sjit_asm_cqo(SjitAsm *a);
void sjit_asm_idiv_r(SjitAsm *a, int reg);           /* rdx:rax / reg */
void sjit_asm_shl_imm8(SjitAsm *a, int reg, int imm);

void sjit_asm_push(SjitAsm *a, int reg);
void sjit_asm_pop(SjitAsm *a, int reg);
void sjit_asm_call_abs(SjitAsm *a, void *fn);
void sjit_asm_ret(SjitAsm *a);
void sjit_asm_leave(SjitAsm *a);

void sjit_asm_jmp(SjitAsm *a, int label);
void sjit_asm_jcc(SjitAsm *a, JitCond cc, int label);

/* setcc al/cl/dl then movzx dst32, src8 (src must be RAX, RCX or RDX). */
void sjit_asm_setcc(SjitAsm *a, JitCond cc, int dst);
void sjit_asm_movzx_r8(SjitAsm *a, int dst, int src);

/* SSE2 moves and double-precision arithmetic (Polish 4: SJIT float ops).
   Float values live in GPRs as raw IEEE-754 bit patterns between ops. */
void sjit_asm_movq_xmm_gpr(SjitAsm *a, JitXmm xmm, int gpr);
void sjit_asm_movq_gpr_xmm(SjitAsm *a, int gpr, JitXmm xmm);
void sjit_asm_cvtsi2sd(SjitAsm *a, JitXmm xmm, int gpr);
void sjit_asm_addsd(SjitAsm *a, JitXmm dst, JitXmm src);
void sjit_asm_subsd(SjitAsm *a, JitXmm dst, JitXmm src);
void sjit_asm_mulsd(SjitAsm *a, JitXmm dst, JitXmm src);
void sjit_asm_divsd(SjitAsm *a, JitXmm dst, JitXmm src);
void sjit_asm_ucomisd(SjitAsm *a, JitXmm a_reg, JitXmm b_reg);

#endif /* BLOOMX_SJIT_X64_H */
