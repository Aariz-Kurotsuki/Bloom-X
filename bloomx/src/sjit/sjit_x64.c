/* sjit/sjit_x64.c — x86-64 encoder for SJIT (Stage 1, see sjit_x64.h). */
#include "sjit_x64.h"

#include <stdlib.h>
#include <string.h>

#define LABEL_UNBOUND ((size_t)-1)

static void out8(SjitAsm *a, unsigned v) {
    if (a->overflow) return;
    if (a->len >= a->cap) {
        size_t nc = a->cap ? a->cap * 2 : 256;
        unsigned char *np = (unsigned char *)realloc(a->code, nc);
        if (!np) { a->overflow = 1; return; }
        a->code = np;
        a->cap = nc;
    }
    a->code[a->len++] = (unsigned char)v;
}

static void out32(SjitAsm *a, uint32_t v) {
    out8(a, v & 0xFF);
    out8(a, (v >> 8) & 0xFF);
    out8(a, (v >> 16) & 0xFF);
    out8(a, (v >> 24) & 0xFF);
}

static void out64(SjitAsm *a, uint64_t v) {
    out32(a, (uint32_t)(v & 0xFFFFFFFFu));
    out32(a, (uint32_t)(v >> 32));
}

void sjit_asm_init(SjitAsm *a) {
    memset(a, 0, sizeof(*a));
}

void sjit_asm_free(SjitAsm *a) {
    if (!a) return;
    free(a->code);
    free(a->patches);
    free(a->label_pos);
    memset(a, 0, sizeof(*a));
}

static void rex(SjitAsm *a, int w, int reg, int index, int base) {
    int r = 0x40 | (w ? 8 : 0) | (((reg >> 3) & 1) << 2) |
            (((index >= 0 ? index : 0) >> 3) & 1) << 1 |
            (((base >= 0 ? base : 0) >> 3) & 1);
    if (r != 0x40) out8(a, (unsigned)r);
}

static void modrm(SjitAsm *a, int mod, int reg, int rm) {
    out8(a, (unsigned)((mod << 6) | ((reg & 7) << 3) | (rm & 7)));
}

/* Generic [base + index*scale + disp] operand (base >= 0; index < 0 = none). */
static void mem_operand(SjitAsm *a, int reg_field, int base, int index,
                        int scale, int32_t disp) {
    int need_sib = index >= 0 || (base & 7) == 4;
    int mod;
    if (disp == 0 && (base & 7) != 5) mod = 0;
    else if (disp >= -128 && disp <= 127) mod = 1;
    else mod = 2;
    modrm(a, mod, reg_field, need_sib ? 4 : base);
    if (need_sib) {
        int idx = index >= 0 ? index : 4;   /* RSP encoding = no index */
        out8(a, (unsigned)(((scale == 8 ? 3 : scale == 4 ? 2 : scale == 2 ? 1 : 0) << 6) |
                           ((idx & 7) << 3) | (base & 7)));
    }
    if (mod == 1) out8(a, (unsigned)(int8_t)disp);
    else if (mod == 2) out32(a, (uint32_t)disp);
}

/* ── Labels and branches ──────────────────────────────────────────────────── */

int sjit_asm_label(SjitAsm *a) {
    if (a->overflow) return -1;
    if (a->label_count >= a->label_cap) {
        int nc = a->label_cap ? a->label_cap * 2 : 32;
        size_t *np = (size_t *)realloc(a->label_pos, (size_t)nc * sizeof(size_t));
        if (!np) { a->overflow = 1; return -1; }
        a->label_pos = np;
        a->label_cap = nc;
    }
    a->label_pos[a->label_count] = LABEL_UNBOUND;
    return a->label_count++;
}

static void patch_rel32(SjitAsm *a, size_t at, int label) {
    if (a->overflow) return;
    if (label < 0 || label >= a->label_count) { a->overflow = 1; return; }
    if (a->label_pos[label] != LABEL_UNBOUND) {
        int32_t rel = (int32_t)((long long)a->label_pos[label] - (long long)(at + 4));
        unsigned char b[4] = { (unsigned char)(rel & 0xFF), (unsigned char)((rel >> 8) & 0xFF),
                               (unsigned char)((rel >> 16) & 0xFF), (unsigned char)((rel >> 24) & 0xFF) };
        if (at + 4 > a->len) { a->overflow = 1; return; }
        memcpy(a->code + at, b, 4);
        return;
    }
    if (a->patch_count >= a->patch_cap) {
        int nc = a->patch_cap ? a->patch_cap * 2 : 32;
        struct SjitAsmPatch *np = (struct SjitAsmPatch *)realloc(
            a->patches, (size_t)nc * sizeof(*np));
        if (!np) { a->overflow = 1; return; }
        a->patches = np;
        a->patch_cap = nc;
    }
    a->patches[a->patch_count].at = at;
    a->patches[a->patch_count].label = label;
    a->patch_count++;
}

int sjit_asm_bind(SjitAsm *a, int label) {
    if (a->overflow || label < 0 || label >= a->label_count) return 0;
    if (a->label_pos[label] != LABEL_UNBOUND) return 0;
    a->label_pos[label] = a->len;
    for (int i = 0; i < a->patch_count; ) {
        if (a->patches[i].label == label) {
            patch_rel32(a, a->patches[i].at, label);
            a->patches[i] = a->patches[--a->patch_count];
        } else {
            i++;
        }
    }
    return 1;
}

void sjit_asm_jmp(SjitAsm *a, int label) {
    out8(a, 0xE9);
    size_t at = a->len;
    out32(a, 0);
    patch_rel32(a, at, label);
}

void sjit_asm_jcc(SjitAsm *a, JitCond cc, int label) {
    out8(a, 0x0F);
    out8(a, 0x80u | (unsigned)cc);
    size_t at = a->len;
    out32(a, 0);
    patch_rel32(a, at, label);
}

/* ── Moves ────────────────────────────────────────────────────────────────── */

void sjit_asm_mov_imm64(SjitAsm *a, int reg, uint64_t v) {
    rex(a, 1, 0, -1, reg);
    out8(a, 0xB8u + (unsigned)(reg & 7));
    out64(a, v);
}

void sjit_asm_mov_imm32(SjitAsm *a, int reg, uint32_t v) {
    rex(a, 0, 0, -1, reg);
    out8(a, 0xB8u + (unsigned)(reg & 7));
    out32(a, v);
}

void sjit_asm_mov_rr(SjitAsm *a, int dst, int src) {
    rex(a, 1, src, -1, dst);
    out8(a, 0x89);
    modrm(a, 3, src, dst);
}

void sjit_asm_mov_r32(SjitAsm *a, int dst, int src) {
    rex(a, 0, src, -1, dst);
    out8(a, 0x89);
    modrm(a, 3, src, dst);
}

void sjit_asm_load(SjitAsm *a, int dst, int base, int index, int scale, int32_t disp) {
    rex(a, 1, dst, index, base);
    out8(a, 0x8B);
    mem_operand(a, dst, base, index, scale, disp);
}

void sjit_asm_store(SjitAsm *a, int base, int index, int scale, int32_t disp, int src) {
    rex(a, 1, src, index, base);
    out8(a, 0x89);
    mem_operand(a, src, base, index, scale, disp);
}

void sjit_asm_load32(SjitAsm *a, int dst, int base, int index, int scale, int32_t disp) {
    rex(a, 0, dst, index, base);
    out8(a, 0x8B);
    mem_operand(a, dst, base, index, scale, disp);
}

void sjit_asm_store32(SjitAsm *a, int base, int32_t disp, int src) {
    rex(a, 0, src, -1, base);
    out8(a, 0x89);
    mem_operand(a, src, base, -1, 0, disp);
}

void sjit_asm_load_u8(SjitAsm *a, int dst, int base, int index) {
    rex(a, 0, dst, index, base);
    out8(a, 0x0F);
    out8(a, 0xB6);
    mem_operand(a, dst, base, index, 0, 0);
}

void sjit_asm_lea(SjitAsm *a, int dst, int base, int32_t disp) {
    rex(a, 1, dst, -1, base);
    out8(a, 0x8D);
    mem_operand(a, dst, base, -1, 0, disp);
}

/* ── Arithmetic / logic ───────────────────────────────────────────────────── */

void sjit_asm_add_rr(SjitAsm *a, int dst, int src) {
    rex(a, 1, src, -1, dst); out8(a, 0x01); modrm(a, 3, src, dst);
}
void sjit_asm_sub_rr(SjitAsm *a, int dst, int src) {
    rex(a, 1, src, -1, dst); out8(a, 0x29); modrm(a, 3, src, dst);
}
void sjit_asm_xor_rr(SjitAsm *a, int dst, int src) {
    rex(a, 1, src, -1, dst); out8(a, 0x31); modrm(a, 3, src, dst);
}
void sjit_asm_and_rr(SjitAsm *a, int dst, int src) {
    rex(a, 1, src, -1, dst); out8(a, 0x21); modrm(a, 3, src, dst);
}
void sjit_asm_or_rr(SjitAsm *a, int dst, int src) {
    rex(a, 1, src, -1, dst); out8(a, 0x09); modrm(a, 3, src, dst);
}
void sjit_asm_cmp_rr(SjitAsm *a, int lhs, int rhs) {
    rex(a, 1, rhs, -1, lhs); out8(a, 0x39); modrm(a, 3, rhs, lhs);
}
void sjit_asm_test_rr(SjitAsm *a, int lhs, int rhs) {
    rex(a, 1, rhs, -1, lhs); out8(a, 0x85); modrm(a, 3, rhs, lhs);
}

static void alu_imm8(SjitAsm *a, int ext, int reg, int imm) {
    rex(a, 1, 0, -1, reg);
    out8(a, 0x83);
    modrm(a, 3, ext, reg);
    out8(a, (unsigned)(imm & 0xFF));
}

void sjit_asm_add_imm8(SjitAsm *a, int reg, int imm) { alu_imm8(a, 0, reg, imm); }
void sjit_asm_and_imm8(SjitAsm *a, int reg, int imm) { alu_imm8(a, 4, reg, imm); }
void sjit_asm_sub_imm8(SjitAsm *a, int reg, int imm) { alu_imm8(a, 5, reg, imm); }
void sjit_asm_or_imm8(SjitAsm *a, int reg, int imm)  { alu_imm8(a, 1, reg, imm); }
void sjit_asm_cmp_imm8(SjitAsm *a, int reg, int imm) { alu_imm8(a, 7, reg, imm); }

void sjit_asm_inc(SjitAsm *a, int reg) {
    rex(a, 1, 0, -1, reg); out8(a, 0xFF); modrm(a, 3, 0, reg);
}
void sjit_asm_dec(SjitAsm *a, int reg) {
    rex(a, 1, 0, -1, reg); out8(a, 0xFF); modrm(a, 3, 1, reg);
}
void sjit_asm_imul_rr(SjitAsm *a, int dst, int src) {
    rex(a, 1, dst, -1, src);
    out8(a, 0x0F); out8(a, 0xAF);
    modrm(a, 3, dst, src);
}
void sjit_asm_neg_r(SjitAsm *a, int reg) {
    rex(a, 1, 0, -1, reg); out8(a, 0xF7); modrm(a, 3, 3, reg);
}
void sjit_asm_cqo(SjitAsm *a) {
    rex(a, 1, 0, -1, 0); out8(a, 0x99);
}
void sjit_asm_idiv_r(SjitAsm *a, int reg) {
    rex(a, 1, 0, -1, reg); out8(a, 0xF7); modrm(a, 3, 7, reg);
}
void sjit_asm_shl_imm8(SjitAsm *a, int reg, int imm) {
    rex(a, 1, 0, -1, reg); out8(a, 0xC1); modrm(a, 3, 4, reg);
    out8(a, (unsigned)(imm & 0xFF));
}

/* ── Stack / calls / returns ──────────────────────────────────────────────── */

void sjit_asm_push(SjitAsm *a, int reg) {
    rex(a, 0, 0, -1, reg);
    out8(a, 0x50u + (unsigned)(reg & 7));
}
void sjit_asm_pop(SjitAsm *a, int reg) {
    rex(a, 0, 0, -1, reg);
    out8(a, 0x58u + (unsigned)(reg & 7));
}
void sjit_asm_call_abs(SjitAsm *a, void *fn) {
    sjit_asm_mov_imm64(a, JIT_RAX, (uint64_t)(uintptr_t)fn);
    out8(a, 0xFF);
    modrm(a, 3, 2, JIT_RAX);
}
void sjit_asm_ret(SjitAsm *a) { out8(a, 0xC3); }
void sjit_asm_leave(SjitAsm *a) { out8(a, 0xC9); }

/* ── Conditional results ──────────────────────────────────────────────────── */

void sjit_asm_setcc(SjitAsm *a, JitCond cc, int dst) {
    /* setcc r/m8 (only the low byte regs rax/rcx/rdx are used: no REX needed). */
    out8(a, 0x0F);
    out8(a, 0x90u | (unsigned)cc);
    modrm(a, 3, 0, dst);
}

void sjit_asm_movzx_r8(SjitAsm *a, int dst, int src) {
    int r = 0x40 | (((dst >> 3) & 1) << 2) | ((src >> 3) & 1);
    if (r != 0x40) out8(a, (unsigned)r);
    out8(a, 0x0F);
    out8(a, 0xB6);
    modrm(a, 3, dst, src);
}

void sjit_asm_movq_xmm_gpr(SjitAsm *a, JitXmm xmm, int gpr) {
    out8(a, 0x66);
    rex(a, 1, (int)xmm, -1, gpr);
    out8(a, 0x0F);
    out8(a, 0x6E);
    modrm(a, 3, (int)xmm, gpr);
}

void sjit_asm_movq_gpr_xmm(SjitAsm *a, int gpr, JitXmm xmm) {
    out8(a, 0x66);
    rex(a, 1, (int)xmm, -1, gpr);
    out8(a, 0x0F);
    out8(a, 0x7E);
    modrm(a, 3, (int)xmm, gpr);
}

void sjit_asm_cvtsi2sd(SjitAsm *a, JitXmm xmm, int gpr) {
    out8(a, 0xF2);
    rex(a, 1, (int)xmm, -1, gpr);
    out8(a, 0x0F);
    out8(a, 0x2A);
    modrm(a, 3, (int)xmm, gpr);
}

static void sse_double_op(SjitAsm *a, unsigned op, JitXmm dst, JitXmm src) {
    out8(a, 0xF2);
    out8(a, 0x0F);
    out8(a, op);
    modrm(a, 3, (int)dst, (int)src);
}

void sjit_asm_addsd(SjitAsm *a, JitXmm dst, JitXmm src) { sse_double_op(a, 0x58, dst, src); }
void sjit_asm_subsd(SjitAsm *a, JitXmm dst, JitXmm src) { sse_double_op(a, 0x5C, dst, src); }
void sjit_asm_mulsd(SjitAsm *a, JitXmm dst, JitXmm src) { sse_double_op(a, 0x59, dst, src); }
void sjit_asm_divsd(SjitAsm *a, JitXmm dst, JitXmm src) { sse_double_op(a, 0x5E, dst, src); }

void sjit_asm_ucomisd(SjitAsm *a, JitXmm a_reg, JitXmm b_reg) {
    out8(a, 0x66);
    out8(a, 0x0F);
    out8(a, 0x2E);
    modrm(a, 3, (int)a_reg, (int)b_reg);
}
