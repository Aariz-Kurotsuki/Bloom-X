/*
 * bloomx/jit/jit_x64.c — minimal x86-64 instruction encoder (Phase 1).
 *
 * Only the instructions needed by the Phase 1 smoke test and the first SJIT
 * code shapes: 64-bit moves of immediates, add/inc/cmp/xor, sub/add rsp,
 * absolute calls, ret, and rel32 jumps with a small forward-label patch list.
 */

#include "jit.h"

#include <stdlib.h>
#include <string.h>

#define LABEL_UNBOUND ((size_t)-1)

void jit_emit_init(JitEmitter *e, JitBuf *b) {
    memset(e, 0, sizeof(*e));
    e->buf = b;
}

void jit_emit_free(JitEmitter *e) {
    if (!e) return;
    free(e->patches);
    free(e->label_pos);
    memset(e, 0, sizeof(*e));
}

/* ── Low-level byte output ─────────────────────────────────────────────────── */

static void emit_u8(JitEmitter *e, unsigned v) {
    if (e->overflow) return;
    unsigned char b = (unsigned char)v;
    if (!jitbuf_append(e->buf, &b, 1)) e->overflow = 1;
}

static void emit_bytes(JitEmitter *e, const unsigned char *p, size_t n) {
    if (e->overflow) return;
    if (!jitbuf_append(e->buf, p, n)) e->overflow = 1;
}

static void emit_u32(JitEmitter *e, uint32_t v) {
    unsigned char b[4] = {
        (unsigned char)(v & 0xFFu),
        (unsigned char)((v >> 8) & 0xFFu),
        (unsigned char)((v >> 16) & 0xFFu),
        (unsigned char)((v >> 24) & 0xFFu)
    };
    emit_bytes(e, b, 4);
}

static void emit_u64(JitEmitter *e, uint64_t v) {
    unsigned char b[8];
    for (int i = 0; i < 8; i++) b[i] = (unsigned char)((v >> (8 * i)) & 0xFFu);
    emit_bytes(e, b, 8);
}

/* Emit a rel32 jump/jcc displacement placeholder and attach it to `label`:
   if the label is already bound (backward jump) the displacement is patched
   immediately, otherwise it is recorded and fixed when the label is bound. */
static void patch_rel32(JitEmitter *e, size_t at, int label) {
    if (e->overflow || !e->buf) return;
    if (label < 0 || label >= e->label_count) { e->overflow = 1; return; }
    if (e->label_pos[label] != LABEL_UNBOUND) {
        size_t target = e->label_pos[label];
        int32_t rel = (int32_t)((long long)target - (long long)(at + 4));
        unsigned char b[4] = {
            (unsigned char)(rel & 0xFF), (unsigned char)((rel >> 8) & 0xFF),
            (unsigned char)((rel >> 16) & 0xFF), (unsigned char)((rel >> 24) & 0xFF)
        };
        if (!jitbuf_write(e->buf, at, b, 4)) e->overflow = 1;
        return;
    }
    if (e->patch_count >= e->patch_cap) {
        int nc = e->patch_cap ? e->patch_cap * 2 : 16;
        struct JitPatch *np = (struct JitPatch *)realloc(e->patches, (size_t)nc * sizeof(*np));
        if (!np) { e->overflow = 1; return; }
        e->patches = np;
        e->patch_cap = nc;
    }
    e->patches[e->patch_count].at = at;
    e->patches[e->patch_count].label = label;
    e->patch_count++;
}

/* ── Labels ────────────────────────────────────────────────────────────────── */

int jit_label_new(JitEmitter *e) {
    if (e->overflow) return -1;
    if (e->label_count >= e->label_cap) {
        int nc = e->label_cap ? e->label_cap * 2 : 16;
        size_t *np = (size_t *)realloc(e->label_pos, (size_t)nc * sizeof(*np));
        if (!np) { e->overflow = 1; return -1; }
        e->label_pos = np;
        e->label_cap = nc;
    }
    e->label_pos[e->label_count] = LABEL_UNBOUND;
    return e->label_count++;
}

int jit_label_bind(JitEmitter *e, int label) {
    if (e->overflow || label < 0 || label >= e->label_count) return 0;
    if (e->label_pos[label] != LABEL_UNBOUND) return 0;
    size_t pos = jitbuf_len(e->buf);
    e->label_pos[label] = pos;

    /* Resolve every pending jump to this label. */
    for (int i = 0; i < e->patch_count; ) {
        if (e->patches[i].label == label) {
            size_t at = e->patches[i].at;
            int32_t rel = (int32_t)((long long)pos - (long long)(at + 4));
            unsigned char b[4] = {
                (unsigned char)(rel & 0xFF), (unsigned char)((rel >> 8) & 0xFF),
                (unsigned char)((rel >> 16) & 0xFF), (unsigned char)((rel >> 24) & 0xFF)
            };
            if (!jitbuf_write(e->buf, at, b, 4)) { e->overflow = 1; return 0; }
            e->patches[i] = e->patches[--e->patch_count];  /* swap-remove */
        } else {
            i++;
        }
    }
    return 1;
}

int jit_label_bound(JitEmitter *e, int label, size_t *pos) {
    if (e->overflow || label < 0 || label >= e->label_count) return 0;
    if (e->label_pos[label] == LABEL_UNBOUND) return 0;
    if (pos) *pos = e->label_pos[label];
    return 1;
}

/* ── Instructions ──────────────────────────────────────────────────────────── */

static unsigned char modrm(int mod, int reg, int rm) {
    return (unsigned char)(((mod & 3) << 6) | ((reg & 7) << 3) | (rm & 7));
}

/* mov r64, imm64  (10 bytes).  Zero-extends into a canonical register. */
void jit_emit_mov_imm64(JitEmitter *e, JitReg reg, uint64_t v) {
    emit_u8(e, 0x48);                                  /* REX.W */
    emit_u8(e, (unsigned)(0xB8 + (reg & 7)));
    emit_u64(e, v);
}

/* xor dst, dst / xor dst, src  (zeroes dst when dst == src). */
void jit_emit_xor_rr(JitEmitter *e, JitReg dst, JitReg src) {
    emit_u8(e, 0x48);                                  /* REX.W */
    emit_u8(e, 0x31);                                  /* XOR r/m64, r64 */
    emit_u8(e, modrm(3, src, dst));
}

/* add dst, src */
void jit_emit_add_rr(JitEmitter *e, JitReg dst, JitReg src) {
    emit_u8(e, 0x48);                                  /* REX.W */
    emit_u8(e, 0x01);                                  /* ADD r/m64, r64 */
    emit_u8(e, modrm(3, src, dst));
}

/* inc r64 */
void jit_emit_inc_r(JitEmitter *e, JitReg reg) {
    emit_u8(e, 0x48);                                  /* REX.W */
    emit_u8(e, 0xFF);                                  /* INC r/m64 */
    emit_u8(e, modrm(3, 0, reg));
}

/* cmp lhs, rhs  →  flags = lhs - rhs */
void jit_emit_cmp_rr(JitEmitter *e, JitReg lhs, JitReg rhs) {
    emit_u8(e, 0x48);                                  /* REX.W */
    emit_u8(e, 0x39);                                  /* CMP r/m64, r64 */
    emit_u8(e, modrm(3, rhs, lhs));
}

/* sub rsp, imm8 */
void jit_emit_sub_rsp(JitEmitter *e, int bytes) {
    emit_u8(e, 0x48);                                  /* REX.W */
    emit_u8(e, 0x83);                                  /* SUB r/m64, imm8 */
    emit_u8(e, modrm(3, 5, JIT_RSP));
    emit_u8(e, (unsigned)(bytes & 0xFF));
}

/* add rsp, imm8 */
void jit_emit_add_rsp(JitEmitter *e, int bytes) {
    emit_u8(e, 0x48);                                  /* REX.W */
    emit_u8(e, 0x83);                                  /* ADD r/m64, imm8 */
    emit_u8(e, modrm(3, 0, JIT_RSP));
    emit_u8(e, (unsigned)(bytes & 0xFF));
}

/* call fn  (absolute; clobbers rax). */
void jit_emit_call_abs(JitEmitter *e, void *fn) {
    emit_u8(e, 0x48);
    emit_u8(e, 0xB8);                                  /* mov rax, fn */
    emit_u64(e, (uint64_t)(uintptr_t)fn);
    emit_u8(e, 0xFF);                                  /* call rax */
    emit_u8(e, 0xD0);
}

void jit_emit_ret(JitEmitter *e) {
    emit_u8(e, 0xC3);
}

int jit_emit_jmp_label(JitEmitter *e, int label) {
    if (e->overflow) return 0;
    emit_u8(e, 0xE9);                                  /* JMP rel32 */
    size_t at = jitbuf_len(e->buf);
    emit_u32(e, 0);
    patch_rel32(e, at, label);
    return !e->overflow;
}

int jit_emit_jcc_label(JitEmitter *e, JitCond cc, int label) {
    if (e->overflow) return 0;
    emit_u8(e, 0x0F);                                  /* Jcc rel32 */
    emit_u8(e, (unsigned)(0x80 + (cc & 0xF)));
    size_t at = jitbuf_len(e->buf);
    emit_u32(e, 0);
    patch_rel32(e, at, label);
    return !e->overflow;
}

/* ── Integer math helpers (used by the math compiler) ──────────────────────── */

void jit_emit_push_r(JitEmitter *e, JitReg reg) { emit_u8(e, (unsigned)(0x50 + (reg & 7))); }
void jit_emit_pop_r(JitEmitter *e, JitReg reg)  { emit_u8(e, (unsigned)(0x58 + (reg & 7))); }

/* mov dst, src */
void jit_emit_mov_rr(JitEmitter *e, JitReg dst, JitReg src) {
    emit_u8(e, 0x48);
    emit_u8(e, 0x89);                                  /* MOV r/m64, r64 */
    emit_u8(e, modrm(3, src, dst));
}

/* sub dst, src */
void jit_emit_sub_rr(JitEmitter *e, JitReg dst, JitReg src) {
    emit_u8(e, 0x48);
    emit_u8(e, 0x29);                                  /* SUB r/m64, r64 */
    emit_u8(e, modrm(3, src, dst));
}

/* imul dst, src  (sets OF on signed overflow) */
void jit_emit_imul_rr(JitEmitter *e, JitReg dst, JitReg src) {
    emit_u8(e, 0x48);
    emit_u8(e, 0x0F);
    emit_u8(e, 0xAF);                                  /* IMUL r64, r/m64 */
    emit_u8(e, modrm(3, dst, src));
}

/* neg r  (sets OF when r was INT64_MIN) */
void jit_emit_neg_r(JitEmitter *e, JitReg reg) {
    emit_u8(e, 0x48);
    emit_u8(e, 0xF7);                                  /* NEG r/m64 */
    emit_u8(e, modrm(3, 3, reg));
}

/* test r, r  (sets ZF when r == 0) */
void jit_emit_test_rr(JitEmitter *e, JitReg reg) {
    emit_u8(e, 0x48);
    emit_u8(e, 0x85);                                  /* TEST r/m64, r64 */
    emit_u8(e, modrm(3, reg, reg));
}

/* cqo — sign-extend rax into rdx:rax before idiv */
void jit_emit_cqo(JitEmitter *e) {
    emit_u8(e, 0x48);
    emit_u8(e, 0x99);
}

/* idiv r  (quotient in rax, remainder in rdx) */
void jit_emit_idiv_r(JitEmitter *e, JitReg reg) {
    emit_u8(e, 0x48);
    emit_u8(e, 0xF7);                                  /* IDIV r/m64 */
    emit_u8(e, modrm(3, 7, reg));
}

/* cmp r64, imm8 (sign-extended) */
void jit_emit_cmp_imm8(JitEmitter *e, JitReg reg, int imm8) {
    emit_u8(e, 0x48);
    emit_u8(e, 0x83);                                  /* CMP r/m64, imm8 */
    emit_u8(e, modrm(3, 7, reg));
    emit_u8(e, (unsigned)(imm8 & 0xFF));
}

/* mov [base], src  (base must not be rsp/rbp/r12/r13) */
void jit_emit_store_r(JitEmitter *e, JitReg base, JitReg src) {
    emit_u8(e, 0x48);
    emit_u8(e, 0x89);                                  /* MOV r/m64, r64 */
    emit_u8(e, modrm(0, src, base));
}

/* ── SSE2 scalar double helpers ────────────────────────────────────────────── */

/* movq xmm, gpr (xmm low 64 bits ← gpr) */
void jit_emit_movq_xmm_gpr(JitEmitter *e, JitXmm xmm, JitReg gpr) {
    emit_u8(e, 0x66);
    emit_u8(e, 0x48);
    emit_u8(e, 0x0F);
    emit_u8(e, 0x6E);
    emit_u8(e, modrm(3, xmm, gpr));
}

/* movq gpr, xmm (gpr ← xmm low 64 bits) */
void jit_emit_movq_gpr_xmm(JitEmitter *e, JitReg gpr, JitXmm xmm) {
    emit_u8(e, 0x66);
    emit_u8(e, 0x48);
    emit_u8(e, 0x0F);
    emit_u8(e, 0x7E);
    emit_u8(e, modrm(3, xmm, gpr));
}

/* cvtsi2sd xmm, gpr (signed 64-bit integer → double) */
void jit_emit_cvtsi2sd(JitEmitter *e, JitXmm xmm, JitReg gpr) {
    emit_u8(e, 0xF2);
    emit_u8(e, 0x48);
    emit_u8(e, 0x0F);
    emit_u8(e, 0x2A);
    emit_u8(e, modrm(3, xmm, gpr));
}

/* movsd dst, src (register to register) */
void jit_emit_movsd_xmm_xmm(JitEmitter *e, JitXmm dst, JitXmm src) {
    emit_u8(e, 0xF2);
    emit_u8(e, 0x0F);
    emit_u8(e, 0x10);                                  /* MOVSD xmm, xmm/m64 */
    emit_u8(e, modrm(3, dst, src));
}

/* movsd [rsp], xmm */
void jit_emit_movsd_store_rsp(JitEmitter *e, JitXmm xmm) {
    emit_u8(e, 0xF2);
    emit_u8(e, 0x0F);
    emit_u8(e, 0x11);                                  /* MOVSD m64, xmm */
    emit_u8(e, modrm(0, xmm, 4));                      /* rm=100 → SIB */
    emit_u8(e, 0x24);                                  /* SIB: base=rsp */
}

/* movsd xmm, [rsp] */
void jit_emit_movsd_load_rsp(JitEmitter *e, JitXmm xmm) {
    emit_u8(e, 0xF2);
    emit_u8(e, 0x0F);
    emit_u8(e, 0x10);                                  /* MOVSD xmm, m64 */
    emit_u8(e, modrm(0, xmm, 4));
    emit_u8(e, 0x24);
}

void jit_emit_addsd(JitEmitter *e, JitXmm dst, JitXmm src) {
    emit_u8(e, 0xF2); emit_u8(e, 0x0F); emit_u8(e, 0x58); emit_u8(e, modrm(3, dst, src));
}
void jit_emit_subsd(JitEmitter *e, JitXmm dst, JitXmm src) {
    emit_u8(e, 0xF2); emit_u8(e, 0x0F); emit_u8(e, 0x5C); emit_u8(e, modrm(3, dst, src));
}
void jit_emit_mulsd(JitEmitter *e, JitXmm dst, JitXmm src) {
    emit_u8(e, 0xF2); emit_u8(e, 0x0F); emit_u8(e, 0x59); emit_u8(e, modrm(3, dst, src));
}
void jit_emit_divsd(JitEmitter *e, JitXmm dst, JitXmm src) {
    emit_u8(e, 0xF2); emit_u8(e, 0x0F); emit_u8(e, 0x5E); emit_u8(e, modrm(3, dst, src));
}

/* ucomisd a, b (sets ZF when a == b) */
void jit_emit_ucomisd(JitEmitter *e, JitXmm a, JitXmm b) {
    emit_u8(e, 0x66); emit_u8(e, 0x0F); emit_u8(e, 0x2E); emit_u8(e, modrm(3, a, b));
}

/* xorpd dst, src */
void jit_emit_xorpd(JitEmitter *e, JitXmm dst, JitXmm src) {
    emit_u8(e, 0x66); emit_u8(e, 0x0F); emit_u8(e, 0x57); emit_u8(e, modrm(3, dst, src));
}

/* setcc r8  (low byte of dst, low registers only) */
void jit_emit_setcc(JitEmitter *e, JitCond cc, JitReg dst) {
    if (dst >= 4) emit_u8(e, 0x40);                    /* REX for spl/bpl/sil/dil */
    emit_u8(e, 0x0F);
    emit_u8(e, (unsigned)(0x90 + (cc & 0xF)));
    emit_u8(e, modrm(3, 0, dst));
}

/* movzx r32, r8  (zero-extend the low byte of src into dst) */
void jit_emit_movzx_r8(JitEmitter *e, JitReg dst, JitReg src) {
    if (src >= 4) emit_u8(e, 0x40);
    emit_u8(e, 0x0F);
    emit_u8(e, 0xB6);
    emit_u8(e, modrm(3, dst, src));
}

/* and dst8, src8 */
void jit_emit_and8_rr(JitEmitter *e, JitReg dst, JitReg src) {
    if (dst >= 4 || src >= 4) emit_u8(e, 0x40);
    emit_u8(e, 0x20);                                  /* AND r/m8, r8 */
    emit_u8(e, modrm(3, src, dst));
}

/* or dst8, src8 */
void jit_emit_or8_rr(JitEmitter *e, JitReg dst, JitReg src) {
    if (dst >= 4 || src >= 4) emit_u8(e, 0x40);
    emit_u8(e, 0x08);                                  /* OR r/m8, r8 */
    emit_u8(e, modrm(3, src, dst));
}

/* cvttsd2si r64, xmm  (truncate toward zero; 0x8000000000000000 on overflow) */
void jit_emit_cvttsd2si(JitEmitter *e, JitReg dst, JitXmm src) {
    emit_u8(e, 0xF2);
    emit_u8(e, 0x48);
    emit_u8(e, 0x0F);
    emit_u8(e, 0x2C);                                  /* CVTTSD2SI r64, xmm/m64 */
    emit_u8(e, modrm(3, dst, src));
}

/* mov dst, [base + off]  (base must not be rsp/rbp/r12/r13; off int32) */
void jit_emit_load_r_off(JitEmitter *e, JitReg dst, JitReg base, int off) {
    emit_u8(e, 0x48);
    emit_u8(e, 0x8B);                                  /* MOV r64, r/m64 */
    if (off == 0) {
        emit_u8(e, modrm(0, dst, base));
    } else if (off >= -128 && off <= 127) {
        emit_u8(e, modrm(1, dst, base));
        emit_u8(e, (unsigned)(off & 0xFF));
    } else {
        emit_u8(e, modrm(2, dst, base));               /* disp32 */
        emit_u32(e, (uint32_t)off);
    }
}

/* mov dst32, [base + off]  (zero-extends into the 64-bit register) */
void jit_emit_load_r32_off(JitEmitter *e, JitReg dst, JitReg base, int off) {
    emit_u8(e, 0x8B);                                  /* MOV r32, r/m32 */
    if (off == 0) {
        emit_u8(e, modrm(0, dst, base));
    } else if (off >= -128 && off <= 127) {
        emit_u8(e, modrm(1, dst, base));
        emit_u8(e, (unsigned)(off & 0xFF));
    } else {
        emit_u8(e, modrm(2, dst, base));               /* disp32 */
        emit_u32(e, (uint32_t)off);
    }
}

/* sub rsp, imm32 (for frames larger than 127 bytes) */
void jit_emit_sub_rsp32(JitEmitter *e, int bytes) {
    emit_u8(e, 0x48);                                  /* REX.W */
    emit_u8(e, 0x81);                                  /* SUB r/m64, imm32 */
    emit_u8(e, modrm(3, 5, JIT_RSP));
    emit_u32(e, (uint32_t)bytes);
}

/* mov [base + off], src  (base must not be rsp/rbp/r12/r13; off int32) */
void jit_emit_store_r_off(JitEmitter *e, JitReg base, JitReg src, int off) {
    emit_u8(e, 0x48);
    emit_u8(e, 0x89);                                  /* MOV r/m64, r64 */
    if (off == 0) {
        emit_u8(e, modrm(0, src, base));
    } else if (off >= -128 && off <= 127) {
        emit_u8(e, modrm(1, src, base));
        emit_u8(e, (unsigned)(off & 0xFF));
    } else {
        emit_u8(e, modrm(2, src, base));               /* disp32 */
        emit_u32(e, (uint32_t)off);
    }
}

/* movsd xmm, [base + off]  (base must not be rsp/rbp/r12/r13; off int32) */
void jit_emit_movsd_load_off(JitEmitter *e, JitXmm xmm, JitReg base, int off) {
    emit_u8(e, 0xF2);
    emit_u8(e, 0x0F);
    emit_u8(e, 0x10);                                  /* MOVSD xmm, m64 */
    if (off == 0) {
        emit_u8(e, modrm(0, xmm, base));
    } else if (off >= -128 && off <= 127) {
        emit_u8(e, modrm(1, xmm, base));
        emit_u8(e, (unsigned)(off & 0xFF));
    } else {
        emit_u8(e, modrm(2, xmm, base));               /* disp32 */
        emit_u32(e, (uint32_t)off);
    }
}
