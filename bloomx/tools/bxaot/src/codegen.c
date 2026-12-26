/* codegen.c — direct x86-64 machine-code emitter and static ELF64 writer.
 *
 * Pipeline: typed AST -> code buffer (machine code + runtime helpers) ->
 * data buffer (string objects, globals, error messages) -> ELF64 with two
 * PT_LOAD segments (RX code+headers, RW data).  The generated executables
 * are freestanding Linux programs that use raw syscalls (mmap, write, exit);
 * no libc, assembler or dynamic loader is involved.
 *
 * Register conventions in generated code:
 *   - expression results in RAX (ints/bools as 64-bit values, str/list as
 *     pointers to heap/data objects)
 *   - temporaries pushed on the machine stack across sub-expressions
 *   - internal functions: System V-style args RDI, RSI, RDX, RCX, R8, R9,
 *     result in RAX, locals at negative RBP offsets.  All helpers preserve
 *     RBP/RSP/RBX and only clobber caller-saved registers.
 */
#include "bxaot.h"
#include <stdarg.h>

#define CODE_FOFF 0x1000
#define CODE_VADDR 0x401000ULL
#define ELF_BASE 0x400000ULL
#define HEAP_SIZE 0x40000000ULL      /* 1 GiB of virtual address space */

enum {
    RAX = 0, RCX = 1, RDX = 2, RBX = 3, RSP = 4, RBP = 5, RSI = 6, RDI = 7,
    R8 = 8, R9 = 9, R10 = 10, R11 = 11, R12 = 12, R13 = 13, R14 = 14, R15 = 15
};

/* Data globals at fixed offsets. */
enum { D_HEAP_PTR = 0, D_HEAP_END = 8, D_STACK_DEPTH = 16, D_GLOBALS_SIZE = 24 };

typedef enum { FIX_REL32, FIX_DATA32 } FixKind;
typedef struct { FixKind kind; size_t at; int target; uint32_t addend; } Fixup;
typedef struct { char *data; size_t len; uint32_t off; } StrLit;

typedef struct {
    uint8_t *code; size_t clen, ccap;
    int *lab; int nlab, labcap;
    Fixup *fix; int nfix, fixcap;
    uint8_t *data; size_t dlen, dcap;
    StrLit *strs; int nstrs, strscap;
    const char *file;
    Program *prog;

    int lbl_rt_error, lbl_rt_oom, lbl_rt_alloc, lbl_rt_list_new, lbl_rt_list_copy;
    int lbl_rt_list_push, lbl_rt_list_pop, lbl_rt_list_get, lbl_rt_list_set;
    int lbl_rt_list_eq, lbl_rt_str_eq, lbl_rt_str_concat, lbl_rt_str_get;
    int lbl_rt_print_int, lbl_rt_print_str, lbl_rt_print_bool, lbl_rt_print_list;
    int lbl_rt_print_space, lbl_rt_newline, lbl_rt_write_raw;
    int lbl_start, lbl_main_entry;

    uint32_t lit_lbracket, lit_rbracket, lit_comma_space, lit_true, lit_false;
    uint32_t lit_newline, lit_space, str_empty;
    uint32_t msg_oom, msg_overflow_add, msg_overflow_sub, msg_overflow_mul,
             msg_overflow_neg, msg_div_zero, msg_div_overflow, msg_mod_overflow,
             msg_list_oob, msg_list_pop_empty, msg_str_oob, msg_stack_overflow,
             msg_breakpoint;
} CG;

/* ── low-level emission ───────────────────────────────────────────────── */
static void emit8(CG *g, uint8_t b) {
    if (g->clen == g->ccap) {
        g->ccap = g->ccap ? g->ccap * 2 : 4096;
        g->code = xrealloc(g->code, g->ccap);
    }
    g->code[g->clen++] = b;
}
static void emit32(CG *g, uint32_t v) {
    emit8(g, (uint8_t)v); emit8(g, (uint8_t)(v >> 8));
    emit8(g, (uint8_t)(v >> 16)); emit8(g, (uint8_t)(v >> 24));
}
static void emit64(CG *g, uint64_t v) {
    uint32_t lo = (uint32_t)v, hi = (uint32_t)(v >> 32);
    emit32(g, lo); emit32(g, hi);
}

static int new_label(CG *g) {
    if (g->nlab == g->labcap) {
        g->labcap = g->labcap ? g->labcap * 2 : 64;
        g->lab = xrealloc(g->lab, (size_t)g->labcap * sizeof(int));
    }
    g->lab[g->nlab] = -1;
    return g->nlab++;
}
static void bind_label(CG *g, int id) {
    if (id < 0 || id >= g->nlab) { fprintf(stderr, "bxaot: internal: bad label\n"); exit(BXAOT_EXIT_COMPILE); }
    g->lab[id] = (int)g->clen;
}
static void add_fix(CG *g, FixKind k, size_t at, int target, uint32_t addend) {
    if (g->nfix == g->fixcap) {
        g->fixcap = g->fixcap ? g->fixcap * 2 : 128;
        g->fix = xrealloc(g->fix, (size_t)g->fixcap * sizeof(Fixup));
    }
    Fixup f = { k, at, target, addend };
    g->fix[g->nfix++] = f;
}
static void emit_rel32(CG *g, int label) {
    /* placeholder patched at finalization; rel32 starts at current offset */
    add_fix(g, FIX_REL32, g->clen, label, 0);
    emit32(g, 0);
}
static void emit_data32(CG *g, uint32_t data_off, uint32_t addend) {
    add_fix(g, FIX_DATA32, g->clen, 0, data_off + addend);
    emit32(g, 0);
}

static void rex_force(CG *g, int w, int reg, int idx, int rm) {
    uint8_t r = 0x40;
    if (w) r |= 8;
    if (reg >= 8) r |= 4;
    if (idx >= 8) r |= 2;
    if (rm >= 8) r |= 1;
    emit8(g, r);
}
static void modrm(CG *g, int mod, int reg, int rm) {
    emit8(g, (uint8_t)((mod << 6) | ((reg & 7) << 3) | (rm & 7)));
}
static void op_rex(CG *g, int w, int reg, int rm) {
    if (w || reg >= 8 || rm >= 8) rex_force(g, w, reg, 0, rm);
}

static void mov_r64_r64(CG *g, int dst, int src) {
    op_rex(g, 1, src, dst);
    emit8(g, 0x89);
    modrm(g, 3, src, dst);
}
static void mov_r64_imm64(CG *g, int dst, uint64_t v) {
    rex_force(g, 1, 0, 0, dst);
    emit8(g, (uint8_t)(0xB8 + (dst & 7)));
    emit64(g, v);
}
static void mov_r64_imm32s(CG *g, int dst, int32_t v) {
    rex_force(g, 1, 0, 0, dst);
    emit8(g, 0xC7);
    modrm(g, 3, 0, dst);
    emit32(g, (uint32_t)v);
}
static void mov_r32_imm32(CG *g, int dst, uint32_t v) {
    if (dst >= 8) rex_force(g, 0, 0, 0, dst);
    emit8(g, (uint8_t)(0xB8 + (dst & 7)));
    emit32(g, v);
}
/* mov r32, imm32 with a data-address fixup (zero-extends to r64) */
static void mov_r32_data(CG *g, int dst, uint32_t data_off, uint32_t addend) {
    if (dst >= 8) rex_force(g, 0, 0, 0, dst);
    emit8(g, (uint8_t)(0xB8 + (dst & 7)));
    emit_data32(g, data_off, addend);
}
static void mov_r64_mabs(CG *g, int dst, uint32_t data_off) {
    rex_force(g, 1, dst, 0, 0);
    emit8(g, 0x8B);
    modrm(g, 0, dst, 4);
    emit8(g, 0x25); /* SIB: base=101 none, index=100 none, scale=0 */
    emit_data32(g, data_off, 0);
}
static void mov_mabs_r64(CG *g, uint32_t data_off, int src) {
    rex_force(g, 1, src, 0, 0);
    emit8(g, 0x89);
    modrm(g, 0, src, 4);
    emit8(g, 0x25);
    emit_data32(g, data_off, 0);
}
/* Emit ModRM (+ SIB when base is RSP/R12) for [base + disp32].
 * The caller has already emitted REX with the right R/X/B bits. */
static void emit_mod_disp32_base(CG *g, int reg, int base, int32_t disp) {
    if ((base & 7) == 4) {
        modrm(g, 2, reg, 4);
        emit8(g, (uint8_t)((4 << 3) | (base & 7)));  /* index=none, base */
    } else {
        modrm(g, 2, reg, base);
    }
    emit32(g, (uint32_t)disp);
}
static void mov_r64_m64(CG *g, int dst, int base, int32_t disp) {
    op_rex(g, 1, dst, base);
    emit8(g, 0x8B);
    emit_mod_disp32_base(g, dst, base, disp);
}
static void mov_m64_r64(CG *g, int base, int32_t disp, int src) {
    op_rex(g, 1, src, base);
    emit8(g, 0x89);
    emit_mod_disp32_base(g, src, base, disp);
}
static void mov_m64_imm32s(CG *g, int base, int32_t disp, int32_t imm) {
    rex_force(g, 1, 0, 0, base);
    emit8(g, 0xC7);
    emit_mod_disp32_base(g, 0, base, disp);
    emit32(g, (uint32_t)imm);
}
static void lea_r64(CG *g, int dst, int base, int32_t disp) {
    op_rex(g, 1, dst, base);
    emit8(g, 0x8D);
    emit_mod_disp32_base(g, dst, base, disp);
}
static void lea_r64_idx(CG *g, int dst, int base, int idx, int scale) {
    /* lea dst, [base + idx*scale] */
    rex_force(g, 1, dst, idx, base);
    emit8(g, 0x8D);
    int sc = scale == 8 ? 3 : scale == 4 ? 2 : scale == 2 ? 1 : 0;
    modrm(g, 1, dst, 4);
    emit8(g, (uint8_t)((sc << 6) | ((idx & 7) << 3) | (base & 7)));
    emit8(g, 0);
}
static void add_r64_r64(CG *g, int dst, int src) {
    op_rex(g, 1, src, dst);
    emit8(g, 0x01);
    modrm(g, 3, src, dst);
}
static void sub_r64_r64(CG *g, int dst, int src) {
    op_rex(g, 1, src, dst);
    emit8(g, 0x29);
    modrm(g, 3, src, dst);
}
static void xor_r32_imm8(CG *g, int dst, uint8_t imm) {
    if (dst >= 8) rex_force(g, 0, 0, 0, dst);
    emit8(g, 0x83);
    modrm(g, 3, 6, dst);
    emit8(g, imm);
}
static void xor_r32_r32(CG *g, int dst, int src) {
    op_rex(g, 0, src, dst);
    emit8(g, 0x31);
    modrm(g, 3, src, dst);
}
static void imul_r64_r64(CG *g, int dst, int src) {
    op_rex(g, 1, dst, src);
    emit8(g, 0x0F); emit8(g, 0xAF);
    modrm(g, 3, dst, src);
}
static void add_r64_imm32(CG *g, int dst, int32_t imm) {
    rex_force(g, 1, 0, 0, dst);
    emit8(g, 0x81);
    modrm(g, 3, 0, dst);
    emit32(g, (uint32_t)imm);
}
static void sub_r64_imm32(CG *g, int dst, int32_t imm) {
    rex_force(g, 1, 0, 0, dst);
    emit8(g, 0x81);
    modrm(g, 3, 5, dst);
    emit32(g, (uint32_t)imm);
}
static void and_r64_imm32(CG *g, int dst, int32_t imm) {
    rex_force(g, 1, 0, 0, dst);
    emit8(g, 0x81);
    modrm(g, 3, 4, dst);
    emit32(g, (uint32_t)imm);
}
static void cmp_r64_r64(CG *g, int a, int b) { /* flags for a - b */
    op_rex(g, 1, b, a);
    emit8(g, 0x39);
    modrm(g, 3, b, a);
}
static void cmp_r64_imm32(CG *g, int a, int32_t imm) {
    rex_force(g, 1, 0, 0, a);
    emit8(g, 0x81);
    modrm(g, 3, 7, a);
    emit32(g, (uint32_t)imm);
}
static void cmp_r64_mabs(CG *g, int a, uint32_t data_off) {
    rex_force(g, 1, a, 0, 0);
    emit8(g, 0x3B);
    modrm(g, 0, a, 4);
    emit8(g, 0x25);
    emit_data32(g, data_off, 0);
}
static void test_r64_r64(CG *g, int a, int b) {
    op_rex(g, 1, b, a);
    emit8(g, 0x85);
    modrm(g, 3, b, a);
}
static void neg_r64(CG *g, int r) {
    rex_force(g, 1, 0, 0, r);
    emit8(g, 0xF7);
    modrm(g, 3, 3, r);
}
static void cqo(CG *g) { emit8(g, 0x48); emit8(g, 0x99); }
static void idiv_r64(CG *g, int r) {
    rex_force(g, 1, 0, 0, r);
    emit8(g, 0xF7);
    modrm(g, 3, 7, r);
}
static void div_r64(CG *g, int r) {
    rex_force(g, 1, 0, 0, r);
    emit8(g, 0xF7);
    modrm(g, 3, 6, r);
}
static void setcc_al(CG *g, uint8_t cc) {
    emit8(g, 0x0F); emit8(g, (uint8_t)(0x90 | cc));
    emit8(g, 0xC0); /* setcc al */
}
static void movzx_eax_al(CG *g) {
    emit8(g, 0x0F); emit8(g, 0xB6); emit8(g, 0xC0);
}
static void jcc_label(CG *g, uint8_t cc, int label) {
    emit8(g, 0x0F); emit8(g, (uint8_t)(0x80 | cc));
    emit_rel32(g, label);
}
static void jmp_label(CG *g, int label) {
    emit8(g, 0xE9);
    emit_rel32(g, label);
}
static void call_label(CG *g, int label) {
    emit8(g, 0xE8);
    emit_rel32(g, label);
}
static void push_r(CG *g, int r) {
    if (r >= 8) emit8(g, 0x41);
    emit8(g, (uint8_t)(0x50 + (r & 7)));
}
static void pop_r(CG *g, int r) {
    if (r >= 8) emit8(g, 0x41);
    emit8(g, (uint8_t)(0x58 + (r & 7)));
}
static void ret(CG *g) { emit8(g, 0xC3); }
static void syscall_op(CG *g) { emit8(g, 0x0F); emit8(g, 0x05); }
static void ud2(CG *g) { emit8(g, 0x0F); emit8(g, 0x0B); }
static void shl_r64_imm8(CG *g, int r, uint8_t n) {
    rex_force(g, 1, 0, 0, r);
    emit8(g, 0xC1);
    modrm(g, 3, 4, r);
    emit8(g, n);
}
static void inc_r64(CG *g, int r) {
    rex_force(g, 1, 0, 0, r);
    emit8(g, 0xFF);
    modrm(g, 3, 0, r);
}
static void dec_r64(CG *g, int r) {
    rex_force(g, 1, 0, 0, r);
    emit8(g, 0xFF);
    modrm(g, 3, 1, r);
}
static int sib_scale(int scale) { return scale == 8 ? 3 : scale == 4 ? 2 : scale == 2 ? 1 : 0; }
static void mov_r64_midx(CG *g, int dst, int base, int idx, int scale) {
    /* mov dst, [base + idx*scale] */
    rex_force(g, 1, dst, idx, base);
    emit8(g, 0x8B);
    modrm(g, 1, dst, 4);
    emit8(g, (uint8_t)((sib_scale(scale) << 6) | ((idx & 7) << 3) | (base & 7)));
    emit8(g, 0);
}
static void mov_midx_r64(CG *g, int base, int idx, int scale, int src) {
    rex_force(g, 1, src, idx, base);
    emit8(g, 0x89);
    modrm(g, 1, src, 4);
    emit8(g, (uint8_t)((sib_scale(scale) << 6) | ((idx & 7) << 3) | (base & 7)));
    emit8(g, 0);
}

/* ── data section management ──────────────────────────────────────────── */
static uint32_t data_reserve(CG *g, size_t n, size_t align) {
    size_t off = (g->dlen + align - 1) & ~(align - 1);
    if (off + n > g->dcap) {
        size_t ncap = g->dcap ? g->dcap : 1024;
        while (ncap < off + n) ncap *= 2;
        g->data = xrealloc(g->data, ncap);
        g->dcap = ncap;
    }
    if (off > g->dlen) memset(g->data + g->dlen, 0, off - g->dlen);
    memset(g->data + off, 0, n);
    g->dlen = off + n;
    return (uint32_t)off;
}
static uint32_t data_add(CG *g, const void *bytes, size_t n, size_t align) {
    uint32_t off = data_reserve(g, n, align);
    memcpy(g->data + off, bytes, n);
    return off;
}
/* Message object: [u64 byte length][bytes...] (8-byte aligned). */
static uint32_t add_message(CG *g, const char *text) {
    size_t n = strlen(text);
    uint32_t off = data_reserve(g, 8 + n, 8);
    uint64_t l = n;
    memcpy(g->data + off, &l, 8);
    memcpy(g->data + off + 8, text, n);
    return off;
}
/* String object: [u64 byte length][bytes...][NUL padding], 8-byte aligned.
 * Returns data offset.  Identical literals share one object. */
static uint32_t intern_string(CG *g, const char *bytes, size_t len) {
    for (int i = 0; i < g->nstrs; i++) {
        if (g->strs[i].len == len && (len == 0 || !memcmp(g->strs[i].data, bytes, len)))
            return g->strs[i].off;
    }
    uint32_t off = data_reserve(g, 8 + len + 1, 8);
    uint64_t l = len;
    memcpy(g->data + off, &l, 8);
    if (len) memcpy(g->data + off + 8, bytes, len);
    g->data[off + 8 + len] = 0;
    if (g->nstrs == g->strscap) {
        g->strscap = g->strscap ? g->strscap * 2 : 16;
        g->strs = xrealloc(g->strs, (size_t)g->strscap * sizeof(StrLit));
    }
    StrLit s;
    s.data = xmalloc(len + 1);
    if (len) memcpy(s.data, bytes, len);
    s.data[len] = 0;
    s.len = len; s.off = off;
    g->strs[g->nstrs++] = s;
    return off;
}

/* Trap: if condition (flags set by caller) would jump to fail_cc, call
 * runtime_error with message.  Emits:
 *     j<ok_cc> ok
 *     mov esi, msg ; mov edx, len ; jmp rt_error
 *  ok:
 * The caller passes the *opposite* condition code (ok_cc).
 */
static void emit_trap_jcc(CG *g, uint8_t ok_cc, uint32_t msg_off) {
    int ok = new_label(g);
    jcc_label(g, ok_cc, ok);
    mov_r32_data(g, RSI, msg_off, 8);   /* message bytes after length prefix */
    mov_r64_mabs(g, RDX, msg_off);      /* length */
    jmp_label(g, g->lbl_rt_error);
    bind_label(g, ok);
}
static void emit_trap_always(CG *g, uint32_t msg_off) {
    mov_r32_data(g, RSI, msg_off, 8);
    mov_r64_mabs(g, RDX, msg_off);
    jmp_label(g, g->lbl_rt_error);
}
#define CC_O 0
#define CC_NO 1
#define CC_B 2
#define CC_AE 3
#define CC_E 4
#define CC_NE 5
#define CC_BE 6
#define CC_A 7
#define CC_L 12
#define CC_GE 13
#define CC_LE 14
#define CC_G 15

/* ── byte-level helpers used by runtime helpers ───────────────────────── */
static void movzx_r32_m8(CG *g, int dst, int base, int idx, int32_t disp) {
    rex_force(g, 0, dst, idx, base);
    emit8(g, 0x0F); emit8(g, 0xB6);
    modrm(g, 1, dst, 4);
    emit8(g, (uint8_t)(((idx & 7) << 3) | (base & 7)));
    emit8(g, (uint8_t)disp);
}
static void mov_m8_sib_r8(CG *g, int base, int idx, int32_t disp, int src) {
    uint8_t rex = 0x40;
    if (src >= 8) rex |= 4;
    if (idx >= 8) rex |= 2;
    if (base >= 8) rex |= 1;
    if (rex != 0x40 || src >= 4) emit8(g, rex);
    emit8(g, 0x88);
    modrm(g, 1, src, 4);
    emit8(g, (uint8_t)(((idx & 7) << 3) | (base & 7)));
    emit8(g, (uint8_t)disp);
}
static void mov_m8_disp_r8(CG *g, int base, int32_t disp, int src) {
    uint8_t rex = 0x40;
    if (src >= 8) rex |= 4;
    if (base >= 8) rex |= 1;
    if (rex != 0x40 || src >= 4) emit8(g, rex);
    emit8(g, 0x88);
    int mod = (disp == 0 && (base & 7) != 5) ? 0 : 1;
    modrm(g, mod, src, base);
    if (mod == 1) emit8(g, (uint8_t)disp);
    else if (mod == 2) emit32(g, (uint32_t)disp);
}

/* ── runtime helpers (emitted in machine code, Linux x86-64 syscalls) ─── */
static void emit_runtime(CG *g) {
    /* shared error exit: rsi = message bytes, rdx = length */
    bind_label(g, g->lbl_rt_error);
    mov_r32_imm32(g, RAX, 1);        /* SYS_write */
    mov_r32_imm32(g, RDI, 2);        /* stderr */
    syscall_op(g);
    mov_r32_imm32(g, RAX, 60);       /* SYS_exit */
    mov_r32_imm32(g, RDI, BXAOT_EXIT_RUNTIME);
    syscall_op(g);
    ud2(g);

    bind_label(g, g->lbl_rt_oom);
    emit_trap_always(g, g->msg_oom);

    /* rt_write_raw(rsi=ptr, rdx=len): write to stdout, no newline */
    bind_label(g, g->lbl_rt_write_raw);
    mov_r32_imm32(g, RAX, 1);
    mov_r32_imm32(g, RDI, 1);
    syscall_op(g);
    ret(g);

    /* rt_alloc(rdi=size) -> rax */
    bind_label(g, g->lbl_rt_alloc);
    add_r64_imm32(g, RDI, 15);
    and_r64_imm32(g, RDI, -16);
    mov_r64_mabs(g, RAX, D_HEAP_PTR);
    mov_r64_r64(g, RCX, RAX);
    add_r64_r64(g, RCX, RDI);
    cmp_r64_mabs(g, RCX, D_HEAP_END);
    jcc_label(g, CC_A, g->lbl_rt_oom);
    mov_mabs_r64(g, D_HEAP_PTR, RCX);
    ret(g);

    /* rt_list_new(rdi=cap) -> rax */
    bind_label(g, g->lbl_rt_list_new);
    {
        int l_capok = new_label(g), l_havecap = new_label(g);
        push_r(g, RDI);                       /* [rsp+8] = cap after next push */
        mov_r64_imm32s(g, RDI, 24);
        call_label(g, g->lbl_rt_alloc);       /* rax = header (zeroed by mmap) */
        push_r(g, RAX);                       /* [rsp] = hdr, [rsp+8] = cap */
        mov_r64_m64(g, RCX, RSP, 8);
        test_r64_r64(g, RCX, RCX);
        jcc_label(g, CC_NE, l_capok);
        mov_r64_imm32s(g, RCX, 4);
        bind_label(g, l_capok);
        mov_m64_r64(g, RSP, 8, RCX);
        mov_r64_r64(g, RDI, RCX);
        shl_r64_imm8(g, RDI, 3);              /* cap * 8 bytes */
        call_label(g, g->lbl_rt_alloc);       /* rax = element array */
        mov_r64_m64(g, RDX, RSP, 0);          /* hdr */
        mov_r64_m64(g, RCX, RSP, 8);          /* cap */
        mov_m64_r64(g, RDX, 8, RCX);
        mov_m64_r64(g, RDX, 16, RAX);
        mov_r64_r64(g, RAX, RDX);
        add_r64_imm32(g, RSP, 16);
        (void)l_havecap;
        ret(g);
    }

    /* rt_list_copy(rdi=list) -> rax (value semantics) */
    bind_label(g, g->lbl_rt_list_copy);
    {
        int l_copy = new_label(g), l_done = new_label(g);
        push_r(g, RDI);                       /* [rsp+24] src */
        mov_r64_m64(g, RAX, RDI, 0);          /* len */
        mov_r64_m64(g, RCX, RDI, 8);          /* cap */
        push_r(g, RAX);                        /* [rsp+16] len */
        push_r(g, RCX);                        /* [rsp+8] cap */
        mov_r64_r64(g, RDI, RCX);
        call_label(g, g->lbl_rt_list_new);
        push_r(g, RAX);                        /* [rsp] dst */
        mov_r64_m64(g, RCX, RSP, 16);          /* len */
        mov_m64_r64(g, RAX, 0, RCX);           /* dst.len = len */
        mov_r64_m64(g, RSI, RSP, 24);
        mov_r64_m64(g, RSI, RSI, 16);          /* src data */
        mov_r64_m64(g, RDI, RSP, 0);
        mov_r64_m64(g, RDI, RDI, 16);          /* dst data */
        mov_r64_r64(g, RCX, RCX);              /* len already in rcx */
        xor_r32_r32(g, R8, R8);                /* i = 0 */
        bind_label(g, l_copy);
        cmp_r64_r64(g, R8, RCX);
        jcc_label(g, CC_GE, l_done);
        mov_r64_midx(g, RDX, RSI, R8, 8);
        mov_midx_r64(g, RDI, R8, 8, RDX);
        inc_r64(g, R8);
        jmp_label(g, l_copy);
        bind_label(g, l_done);
        mov_r64_m64(g, RAX, RSP, 0);
        add_r64_imm32(g, RSP, 32);
        ret(g);
    }

    /* rt_list_push(rdi=list, rsi=val) */
    bind_label(g, g->lbl_rt_list_push);
    {
        int l_space = new_label(g), l_dbl = new_label(g), l_alloc = new_label(g),
            l_cp = new_label(g), l_cpdone = new_label(g);
        push_r(g, RDI);                        /* [rsp+8] list */
        push_r(g, RSI);                        /* [rsp] val */
        mov_r64_m64(g, RAX, RDI, 0);           /* len */
        mov_r64_m64(g, RCX, RDI, 8);           /* cap */
        cmp_r64_r64(g, RAX, RCX);
        jcc_label(g, CC_L, l_space);
        test_r64_r64(g, RCX, RCX);
        jcc_label(g, CC_NE, l_dbl);
        mov_r64_imm32s(g, RCX, 4);
        jmp_label(g, l_alloc);
        bind_label(g, l_dbl);
        add_r64_r64(g, RCX, RCX);
        bind_label(g, l_alloc);
        push_r(g, RCX);                        /* [rsp] newcap */
        mov_r64_r64(g, RDI, RCX);
        shl_r64_imm8(g, RDI, 3);
        call_label(g, g->lbl_rt_alloc);        /* rax = new data */
        pop_r(g, RCX);                         /* newcap; rsp: val, list */
        mov_r64_m64(g, RDX, RSP, 8);           /* list */
        mov_r64_m64(g, RSI, RDX, 16);          /* old data */
        mov_r64_m64(g, R8, RDX, 0);            /* len */
        xor_r32_r32(g, R9, R9);
        bind_label(g, l_cp);
        cmp_r64_r64(g, R9, R8);
        jcc_label(g, CC_GE, l_cpdone);
        mov_r64_midx(g, R10, RSI, R9, 8);
        mov_midx_r64(g, RAX, R9, 8, R10);
        inc_r64(g, R9);
        jmp_label(g, l_cp);
        bind_label(g, l_cpdone);
        mov_m64_r64(g, RDX, 8, RCX);
        mov_m64_r64(g, RDX, 16, RAX);
        bind_label(g, l_space);
        mov_r64_m64(g, RDI, RSP, 8);           /* list */
        mov_r64_m64(g, RSI, RSP, 0);           /* val */
        mov_r64_m64(g, RAX, RDI, 0);
        mov_r64_m64(g, RCX, RDI, 16);
        mov_midx_r64(g, RCX, RAX, 8, RSI);
        inc_r64(g, RAX);
        mov_m64_r64(g, RDI, 0, RAX);
        add_r64_imm32(g, RSP, 16);
        ret(g);
    }

    /* rt_list_pop(rdi=list) -> rax */
    bind_label(g, g->lbl_rt_list_pop);
    {
        int l_ok = new_label(g);
        mov_r64_m64(g, RAX, RDI, 0);
        test_r64_r64(g, RAX, RAX);
        jcc_label(g, CC_NE, l_ok);
        emit_trap_always(g, g->msg_list_pop_empty);
        bind_label(g, l_ok);
        dec_r64(g, RAX);
        mov_m64_r64(g, RDI, 0, RAX);
        mov_r64_m64(g, RCX, RDI, 16);
        mov_r64_midx(g, RAX, RCX, RAX, 8);
        ret(g);
    }

    /* rt_list_get(rdi=list, rsi=idx) -> rax val */
    bind_label(g, g->lbl_rt_list_get);
    {
        int l_nonneg = new_label(g), l_inb = new_label(g);
        mov_r64_m64(g, RCX, RDI, 0);           /* len */
        test_r64_r64(g, RSI, RSI);
        jcc_label(g, CC_GE, l_nonneg);
        add_r64_r64(g, RSI, RCX);
        bind_label(g, l_nonneg);
        cmp_r64_r64(g, RSI, RCX);
        jcc_label(g, CC_B, l_inb);
        emit_trap_always(g, g->msg_list_oob);
        bind_label(g, l_inb);
        mov_r64_m64(g, RDX, RDI, 16);
        mov_r64_midx(g, RAX, RDX, RSI, 8);
        ret(g);
    }

    /* rt_list_set(rdi=list, rsi=idx, rdx=val) */
    bind_label(g, g->lbl_rt_list_set);
    {
        int l_nonneg = new_label(g), l_inb = new_label(g);
        mov_r64_m64(g, RCX, RDI, 0);
        test_r64_r64(g, RSI, RSI);
        jcc_label(g, CC_GE, l_nonneg);
        add_r64_r64(g, RSI, RCX);
        bind_label(g, l_nonneg);
        cmp_r64_r64(g, RSI, RCX);
        jcc_label(g, CC_B, l_inb);
        emit_trap_always(g, g->msg_list_oob);
        bind_label(g, l_inb);
        mov_r64_m64(g, R8, RDI, 16);
        mov_midx_r64(g, R8, RSI, 8, RDX);
        ret(g);
    }

    /* rt_list_eq(rdi=a, rsi=b) -> rax 0/1 (contents equal) */
    bind_label(g, g->lbl_rt_list_eq);
    {
        int l_loop = new_label(g), l_eq = new_label(g), l_neq = new_label(g);
        mov_r64_m64(g, RCX, RDI, 0);
        mov_r64_m64(g, RDX, RSI, 0);
        cmp_r64_r64(g, RCX, RDX);
        jcc_label(g, CC_NE, l_neq);
        mov_r64_m64(g, RDI, RDI, 16);
        mov_r64_m64(g, RSI, RSI, 16);
        xor_r32_r32(g, R8, R8);
        bind_label(g, l_loop);
        cmp_r64_r64(g, R8, RCX);
        jcc_label(g, CC_GE, l_eq);
        mov_r64_midx(g, R9, RDI, R8, 8);
        mov_r64_midx(g, R10, RSI, R8, 8);
        cmp_r64_r64(g, R9, R10);
        jcc_label(g, CC_NE, l_neq);
        inc_r64(g, R8);
        jmp_label(g, l_loop);
        bind_label(g, l_eq);
        mov_r64_imm32s(g, RAX, 1);
        ret(g);
        bind_label(g, l_neq);
        xor_r32_r32(g, RAX, RAX);
        ret(g);
    }

    /* rt_str_eq(rdi=a, rsi=b) -> rax 0/1 */
    bind_label(g, g->lbl_rt_str_eq);
    {
        int l_loop = new_label(g), l_eq = new_label(g), l_neq = new_label(g);
        mov_r64_m64(g, RCX, RDI, 0);
        mov_r64_m64(g, RDX, RSI, 0);
        cmp_r64_r64(g, RCX, RDX);
        jcc_label(g, CC_NE, l_neq);
        xor_r32_r32(g, R8, R8);
        bind_label(g, l_loop);
        cmp_r64_r64(g, R8, RCX);
        jcc_label(g, CC_GE, l_eq);
        movzx_r32_m8(g, R9, RDI, R8, 8);
        movzx_r32_m8(g, R10, RSI, R8, 8);
        cmp_r64_r64(g, R9, R10);
        jcc_label(g, CC_NE, l_neq);
        inc_r64(g, R8);
        jmp_label(g, l_loop);
        bind_label(g, l_eq);
        mov_r64_imm32s(g, RAX, 1);
        ret(g);
        bind_label(g, l_neq);
        xor_r32_r32(g, RAX, RAX);
        ret(g);
    }

    /* rt_str_concat(rdi=a, rsi=b) -> rax new str */
    bind_label(g, g->lbl_rt_str_concat);
    {
        int l_ca = new_label(g), l_cadone = new_label(g),
            l_cb = new_label(g), l_cbdone = new_label(g);
        push_r(g, RDI);                        /* [rsp+16] a */
        push_r(g, RSI);                        /* [rsp+8] b */
        mov_r64_m64(g, RCX, RDI, 0);           /* lena */
        mov_r64_m64(g, RDX, RSI, 0);           /* lenb */
        add_r64_r64(g, RCX, RDX);
        push_r(g, RCX);                        /* [rsp] total */
        mov_r64_r64(g, RDI, RCX);
        add_r64_imm32(g, RDI, 9);
        call_label(g, g->lbl_rt_alloc);        /* rax = new str */
        mov_r64_r64(g, RDX, RAX);              /* rdx = new str */
        mov_r64_m64(g, RCX, RSP, 0);           /* total */
        mov_m64_r64(g, RDX, 0, RCX);           /* new.len = total */
        lea_r64(g, RDI, RDX, 8);               /* dst bytes */
        /* copy a */
        mov_r64_m64(g, RSI, RSP, 16);
        mov_r64_m64(g, RCX, RSI, 0);
        xor_r32_r32(g, R8, R8);
        bind_label(g, l_ca);
        cmp_r64_r64(g, R8, RCX);
        jcc_label(g, CC_GE, l_cadone);
        movzx_r32_m8(g, R9, RSI, R8, 8);
        mov_m8_sib_r8(g, RDI, R8, 0, R9);
        inc_r64(g, R8);
        jmp_label(g, l_ca);
        bind_label(g, l_cadone);
        /* dst_b = dst + lena */
        lea_r64_idx(g, R11, RDI, RCX, 1);
        mov_r64_m64(g, RSI, RSP, 8);
        mov_r64_m64(g, RCX, RSI, 0);
        xor_r32_r32(g, R8, R8);
        bind_label(g, l_cb);
        cmp_r64_r64(g, R8, RCX);
        jcc_label(g, CC_GE, l_cbdone);
        movzx_r32_m8(g, R9, RSI, R8, 8);
        mov_m8_sib_r8(g, R11, R8, 0, R9);
        inc_r64(g, R8);
        jmp_label(g, l_cb);
        bind_label(g, l_cbdone);
        mov_r64_r64(g, RAX, RDX);
        add_r64_imm32(g, RSP, 24);
        ret(g);
    }

    /* rt_str_get(rdi=str, rsi=idx) -> rax new 1-byte str */
    bind_label(g, g->lbl_rt_str_get);
    {
        int l_nonneg = new_label(g), l_inb = new_label(g);
        push_r(g, RDI);                        /* [rsp+8] str */
        push_r(g, RSI);                        /* [rsp] idx */
        mov_r64_m64(g, RCX, RDI, 0);
        test_r64_r64(g, RSI, RSI);
        jcc_label(g, CC_GE, l_nonneg);
        add_r64_r64(g, RSI, RCX);
        bind_label(g, l_nonneg);
        cmp_r64_r64(g, RSI, RCX);
        jcc_label(g, CC_B, l_inb);
        emit_trap_always(g, g->msg_str_oob);
        bind_label(g, l_inb);
        mov_m64_r64(g, RSP, 0, RSI);           /* save adjusted index for after alloc */
        mov_r64_imm32s(g, RDI, 16);
        call_label(g, g->lbl_rt_alloc);        /* rax = obj */
        mov_m64_imm32s(g, RAX, 0, 1);          /* len = 1 */
        mov_r64_m64(g, RSI, RSP, 0);           /* idx (adjusted) */
        mov_r64_m64(g, RDI, RSP, 8);           /* str */
        movzx_r32_m8(g, R9, RDI, RSI, 8);
        xor_r32_r32(g, R10, R10);
        mov_m8_sib_r8(g, RAX, R10, 8, R9);
        add_r64_imm32(g, RSP, 16);
        ret(g);
    }

    /* rt_print_str(rdi=str) */
    bind_label(g, g->lbl_rt_print_str);
    lea_r64(g, RSI, RDI, 8);
    mov_r64_m64(g, RDX, RDI, 0);
    mov_r32_imm32(g, RAX, 1);
    mov_r32_imm32(g, RDI, 1);
    syscall_op(g);
    ret(g);

    /* rt_newline / rt_print_space */
    bind_label(g, g->lbl_rt_newline);
    mov_r32_data(g, RSI, g->lit_newline, 0);
    mov_r32_imm32(g, RDX, 1);
    call_label(g, g->lbl_rt_write_raw);
    ret(g);
    bind_label(g, g->lbl_rt_print_space);
    mov_r32_data(g, RSI, g->lit_space, 0);
    mov_r32_imm32(g, RDX, 1);
    call_label(g, g->lbl_rt_write_raw);
    ret(g);

    /* rt_print_bool(rdi=bool) */
    bind_label(g, g->lbl_rt_print_bool);
    {
        int l_true = new_label(g);
        test_r64_r64(g, RDI, RDI);
        jcc_label(g, CC_NE, l_true);
        mov_r32_data(g, RSI, g->lit_false, 0);
        mov_r32_imm32(g, RDX, 5);
        call_label(g, g->lbl_rt_write_raw);
        ret(g);
        bind_label(g, l_true);
        mov_r32_data(g, RSI, g->lit_true, 0);
        mov_r32_imm32(g, RDX, 4);
        call_label(g, g->lbl_rt_write_raw);
        ret(g);
    }

    /* rt_print_int(rdi=value): signed decimal, no newline */
    bind_label(g, g->lbl_rt_print_int);
    {
        int l_pos = new_label(g), l_loop = new_label(g), l_nosign = new_label(g);
        sub_r64_imm32(g, RSP, 40);
        mov_r64_r64(g, RAX, RDI);
        xor_r32_r32(g, R11, R11);              /* sign flag */
        test_r64_r64(g, RAX, RAX);
        jcc_label(g, CC_GE, l_pos);
        mov_r64_imm32s(g, R11, 1);
        neg_r64(g, RAX);                       /* unsigned magnitude for INT64_MIN */
        bind_label(g, l_pos);
        lea_r64(g, R10, RSP, 40);              /* write cursor (end) */
        mov_r64_imm32s(g, R9, 10);
        bind_label(g, l_loop);
        xor_r32_r32(g, RDX, RDX);
        div_r64(g, R9);
        add_r64_imm32(g, RDX, '0');
        dec_r64(g, R10);
        mov_m8_disp_r8(g, R10, 0, RDX);
        test_r64_r64(g, RAX, RAX);
        jcc_label(g, CC_NE, l_loop);
        test_r64_r64(g, R11, R11);
        jcc_label(g, CC_E, l_nosign);
        dec_r64(g, R10);
        mov_r64_imm32s(g, RDX, '-');
        mov_m8_disp_r8(g, R10, 0, RDX);
        bind_label(g, l_nosign);
        lea_r64(g, RDX, RSP, 40);
        sub_r64_r64(g, RDX, R10);              /* len */
        mov_r64_r64(g, RSI, R10);
        mov_r32_imm32(g, RAX, 1);
        mov_r32_imm32(g, RDI, 1);
        syscall_op(g);
        add_r64_imm32(g, RSP, 40);
        ret(g);
    }

    /* rt_print_list(rdi=list): "[1, 2, 3]" without newline */
    bind_label(g, g->lbl_rt_print_list);
    {
        int l_loop = new_label(g), l_done = new_label(g), l_after_sep = new_label(g);
        push_r(g, RDI);                        /* [rsp] list */
        xor_r32_r32(g, R10, R10);              /* index — but calls clobber r10! use stack */
        /* we need index across calls: store index and list on stack: push index too */
        push_r(g, R10);                        /* [rsp] idx, [rsp+8] list */
        mov_r32_data(g, RSI, g->lit_lbracket, 0);
        mov_r32_imm32(g, RDX, 1);
        call_label(g, g->lbl_rt_write_raw);
        bind_label(g, l_loop);
        mov_r64_m64(g, R8, RSP, 8);            /* list */
        mov_r64_m64(g, R9, RSP, 0);            /* idx */
        mov_r64_m64(g, RCX, R8, 0);
        cmp_r64_r64(g, R9, RCX);
        jcc_label(g, CC_GE, l_done);
        test_r64_r64(g, R9, R9);
        jcc_label(g, CC_E, l_after_sep);
        mov_r32_data(g, RSI, g->lit_comma_space, 0);
        mov_r32_imm32(g, RDX, 2);
        call_label(g, g->lbl_rt_write_raw);
        bind_label(g, l_after_sep);
        mov_r64_m64(g, R8, RSP, 8);
        mov_r64_m64(g, R9, RSP, 0);
        mov_r64_m64(g, R8, R8, 16);            /* data */
        mov_r64_midx(g, RDI, R8, R9, 8);       /* element */
        call_label(g, g->lbl_rt_print_int);
        mov_r64_m64(g, R9, RSP, 0);
        inc_r64(g, R9);
        mov_m64_r64(g, RSP, 0, R9);
        jmp_label(g, l_loop);
        bind_label(g, l_done);
        mov_r32_data(g, RSI, g->lit_rbracket, 0);
        mov_r32_imm32(g, RDX, 1);
        call_label(g, g->lbl_rt_write_raw);
        add_r64_imm32(g, RSP, 16);
        ret(g);
    }
}


/* ── per-function code generation state ───────────────────────────────── */
typedef struct {
    CG *g;
    Func *fn;
    int ret_label;
    int break_labels[64], cont_labels[64];
    int loop_top;
    size_t frame_imm_off;      /* patch site for 'sub rsp, frame' */
    size_t zero_cnt_imm_off;   /* patch site for zero-loop count */
} FC;

static void gen_expr(FC *F, Expr *e);
static void gen_stmt(FC *F, Stmt *s);

static int slot_disp(int slot) { return -8 * (slot + 1); }
static int alloc_temp(FC *F) { return F->fn->nlocals++; }

static void emit_mov_rbp_slot(CG *g, int slot, int reg) {
    mov_r64_m64(g, reg, RBP, slot_disp(slot));
}
static void emit_store_slot(CG *g, int slot, int reg) {
    mov_m64_r64(g, RBP, slot_disp(slot), reg);
}

/* truthiness of value in RAX (of static type t) -> RAX = 0 or 1 */
static void gen_truthy(FC *F, Type t) {
    CG *g = F->g;
    if (t == TY_STR || t == TY_LIST) mov_r64_m64(g, RAX, RAX, 0);
    test_r64_r64(g, RAX, RAX);
    setcc_al(g, CC_NE);
    movzx_eax_al(g);
}
/* evaluate e and jump to label if falsy */
static void gen_jump_if_false(FC *F, Expr *e, int label) {
    CG *g = F->g;
    gen_expr(F, e);
    if (e->ty == TY_STR || e->ty == TY_LIST) mov_r64_m64(g, RAX, RAX, 0);
    test_r64_r64(g, RAX, RAX);
    jcc_label(g, CC_E, label);
}

static void gen_call(FC *F, Expr *e) {
    CG *g = F->g;
    Builtin bi = e->u.call.bi;
    Expr **args = e->u.call.args;
    int n = e->u.call.nargs;

    if (bi == BI_WRITE) {
        for (int i = 0; i < n; i++) {
            if (i > 0) call_label(g, g->lbl_rt_print_space);
            gen_expr(F, args[i]);
            if (args[i]->ty == TY_STR) mov_r64_r64(g, RDI, RAX);
            else mov_r64_r64(g, RDI, RAX);
            switch (args[i]->ty) {
                case TY_INT: call_label(g, g->lbl_rt_print_int); break;
                case TY_BOOL: call_label(g, g->lbl_rt_print_bool); break;
                case TY_STR: call_label(g, g->lbl_rt_print_str); break;
                case TY_LIST: call_label(g, g->lbl_rt_print_list); break;
                default: break;
            }
        }
        call_label(g, g->lbl_rt_newline);
        return;
    }
    if (bi == BI_STR_LEN || bi == BI_STR_BYTES) {
        gen_expr(F, args[0]);
        mov_r64_m64(g, RAX, RAX, 0);
        return;
    }
    if (bi == BI_STR_CHAR) {
        gen_expr(F, args[0]);
        push_r(g, RAX);
        gen_expr(F, args[1]);
        mov_r64_r64(g, RSI, RAX);
        pop_r(g, RDI);
        call_label(g, g->lbl_rt_str_get);
        return;
    }
    if (bi == BI_LIST_LEN) {
        gen_expr(F, args[0]);
        mov_r64_m64(g, RAX, RAX, 0);
        return;
    }
    if (bi == BI_LIST_PUSH) {
        /* Evaluate the value first: it may contain calls/indexing that
         * clobber RDI, so load the target list pointer only afterwards. */
        gen_expr(F, args[1]);
        push_r(g, RAX);
        emit_mov_rbp_slot(g, args[0]->u.var.slot, RDI);
        pop_r(g, RSI);
        call_label(g, g->lbl_rt_list_push);
        return;
    }
    if (bi == BI_LIST_POP) {
        emit_mov_rbp_slot(g, args[0]->u.var.slot, RDI);
        call_label(g, g->lbl_rt_list_pop);
        return;
    }

    /* user function call: push args left to right, then pop into arg regs */
    for (int i = 0; i < n; i++) {
        gen_expr(F, args[i]);
        /* lists are copied by the callee prologue, so passing the pointer is fine */
        push_r(g, RAX);
    }
    static const int argregs[6] = { RDI, RSI, RDX, RCX, R8, R9 };
    for (int i = n - 1; i >= 0; i--) pop_r(g, argregs[i]);
    call_label(g, e->u.call.fn->codelabel);
}

static void gen_binary(FC *F, Expr *e) {
    CG *g = F->g;
    TokKind op = e->u.binary.op;
    Expr *a = e->u.binary.a, *b = e->u.binary.b;

    if (op == TK_AND || op == TK_OR) {
        int l_short = new_label(g), l_end = new_label(g);
        gen_expr(F, a);
        if (op == TK_AND) {
            test_r64_r64(g, RAX, RAX);
            jcc_label(g, CC_E, l_short);
            gen_expr(F, b);
            jmp_label(g, l_end);
            bind_label(g, l_short);
            xor_r32_r32(g, RAX, RAX);
            bind_label(g, l_end);
        } else {
            test_r64_r64(g, RAX, RAX);
            jcc_label(g, CC_NE, l_short);
            gen_expr(F, b);
            jmp_label(g, l_end);
            bind_label(g, l_short);
            mov_r64_imm32s(g, RAX, 1);
            bind_label(g, l_end);
        }
        return;
    }

    gen_expr(F, a);
    push_r(g, RAX);
    gen_expr(F, b);
    mov_r64_r64(g, RCX, RAX);     /* rhs in rcx */
    pop_r(g, RAX);                /* lhs in rax */

    switch (op) {
        case TK_PLUS:
            if (e->ty == TY_STR) {
                mov_r64_r64(g, RDI, RAX);
                mov_r64_r64(g, RSI, RCX);
                call_label(g, g->lbl_rt_str_concat);
            } else {
                add_r64_r64(g, RAX, RCX);
                emit_trap_jcc(g, CC_NO, g->msg_overflow_add);   /* jo -> trap */
            }
            break;
        case TK_MINUS:
            sub_r64_r64(g, RAX, RCX);
            emit_trap_jcc(g, CC_NO, g->msg_overflow_sub);
            break;
        case TK_STAR:
            imul_r64_r64(g, RAX, RCX);
            emit_trap_jcc(g, CC_NO, g->msg_overflow_mul);
            break;
        case TK_SLASH: case TK_PERCENT: {
            int l_ok = new_label(g);
            test_r64_r64(g, RCX, RCX);
            jcc_label(g, CC_NE, l_ok);
            emit_trap_always(g, g->msg_div_zero);
            bind_label(g, l_ok);
            /* INT64_MIN / -1 overflows (idiv would fault); INT64_MIN % -1 is 0. */
            int l_normal = new_label(g), l_done = new_label(g);
            cmp_r64_imm32(g, RCX, -1);
            jcc_label(g, CC_NE, l_normal);
            mov_r64_imm64(g, RDX, (uint64_t)INT64_MIN);
            cmp_r64_r64(g, RAX, RDX);
            jcc_label(g, CC_NE, l_normal);
            if (op == TK_SLASH) {
                emit_trap_always(g, g->msg_div_overflow);
            } else {
                emit_trap_always(g, g->msg_mod_overflow);
            }
            bind_label(g, l_normal);
            cqo(g);
            idiv_r64(g, RCX);
            if (op == TK_PERCENT) mov_r64_r64(g, RAX, RDX);
            bind_label(g, l_done);
            break;
        }
        case TK_EQEQ: case TK_NEQ: {
            if (e->u.binary.a->ty == TY_STR || e->u.binary.a->ty == TY_LIST) {
                mov_r64_r64(g, RDI, RAX);
                mov_r64_r64(g, RSI, RCX);
                call_label(g, e->u.binary.a->ty == TY_STR ? g->lbl_rt_str_eq : g->lbl_rt_list_eq);
                /* helper returns 1 when equal, 0 otherwise */
                test_r64_r64(g, RAX, RAX);
                setcc_al(g, op == TK_EQEQ ? CC_NE : CC_E);
            } else {
                cmp_r64_r64(g, RAX, RCX);
                setcc_al(g, op == TK_EQEQ ? CC_E : CC_NE);
            }
            movzx_eax_al(g);
            break;
        }
        case TK_LT: case TK_GT: case TK_LE: case TK_GE: {
            cmp_r64_r64(g, RAX, RCX);
            uint8_t cc = op == TK_LT ? CC_L : op == TK_GT ? CC_G : op == TK_LE ? CC_LE : CC_GE;
            setcc_al(g, cc);
            movzx_eax_al(g);
            break;
        }
        default:
            break;
    }
}

static void gen_expr(FC *F, Expr *e) {
    CG *g = F->g;
    switch (e->kind) {
        case EX_INT:
            mov_r64_imm64(g, RAX, (uint64_t)e->u.ival);
            break;
        case EX_BOOL:
            mov_r32_imm32(g, RAX, (uint32_t)e->u.bval);
            break;
        case EX_STR: {
            uint32_t off = intern_string(g, e->u.str.data, e->u.str.len);
            mov_r32_data(g, RAX, off, 0);
            break;
        }
        case EX_VAR:
            emit_mov_rbp_slot(g, e->u.var.slot, RAX);
            break;
        case EX_LIST: {
            int n = e->u.list.n;
            mov_r64_imm32s(g, RDI, n);
            call_label(g, g->lbl_rt_list_new);
            push_r(g, RAX);
            for (int i = 0; i < n; i++) {
                gen_expr(F, e->u.list.items[i]);
                mov_r64_r64(g, RSI, RAX);
                pop_r(g, RDI);
                push_r(g, RDI);
                call_label(g, g->lbl_rt_list_push);
            }
            pop_r(g, RAX);
            break;
        }
        case EX_INDEX:
            gen_expr(F, e->u.index.obj);
            push_r(g, RAX);
            gen_expr(F, e->u.index.idx);
            mov_r64_r64(g, RSI, RAX);
            pop_r(g, RDI);
            call_label(g, e->u.index.obj->ty == TY_LIST ? g->lbl_rt_list_get : g->lbl_rt_str_get);
            break;
        case EX_UNARY:
            gen_expr(F, e->u.unary.a);
            if (e->u.unary.op == TK_MINUS) {
                neg_r64(g, RAX);
                emit_trap_jcc(g, CC_NO, g->msg_overflow_neg);
            } else {
                gen_truthy(F, e->u.unary.a->ty);
                xor_r32_imm8(g, RAX, 1);
            }
            break;
        case EX_BINARY:
            gen_binary(F, e);
            break;
        case EX_CALL:
            gen_call(F, e);
            break;
    }
}

static void gen_block(FC *F, Stmt **body, int n) {
    for (int i = 0; i < n; i++) gen_stmt(F, body[i]);
}

static void gen_stmt(FC *F, Stmt *s) {
    CG *g = F->g;
    switch (s->kind) {
        case ST_LET: {
            gen_expr(F, s->u.let.e);
            if (s->u.let.ty == TY_LIST && s->u.let.e->kind == EX_VAR) {
                mov_r64_r64(g, RDI, RAX);
                call_label(g, g->lbl_rt_list_copy);
            }
            emit_store_slot(g, s->u.let.slot, RAX);
            break;
        }
        case ST_ASSIGN: {
            gen_expr(F, s->u.assign.e);
            if (s->u.assign.ty == TY_LIST && s->u.assign.e->kind == EX_VAR) {
                mov_r64_r64(g, RDI, RAX);
                call_label(g, g->lbl_rt_list_copy);
            }
            emit_store_slot(g, s->u.assign.slot, RAX);
            break;
        }
        case ST_INDEX_ASSIGN: {
            emit_mov_rbp_slot(g, s->u.iset.base->u.var.slot, RAX);
            push_r(g, RAX);
            gen_expr(F, s->u.iset.idx);
            push_r(g, RAX);
            gen_expr(F, s->u.iset.val);
            mov_r64_r64(g, RDX, RAX);
            pop_r(g, RSI);
            pop_r(g, RDI);
            call_label(g, g->lbl_rt_list_set);
            break;
        }
        case ST_IF: {
            int l_end = new_label(g);
            for (int i = 0; i < s->u.ifs.nbr; i++) {
                int l_next = new_label(g);
                gen_jump_if_false(F, s->u.ifs.conds[i], l_next);
                gen_block(F, s->u.ifs.bodies[i], s->u.ifs.nbodies[i]);
                jmp_label(g, l_end);
                bind_label(g, l_next);
            }
            if (s->u.ifs.else_body || s->u.ifs.else_n)
                gen_block(F, s->u.ifs.else_body, s->u.ifs.else_n);
            bind_label(g, l_end);
            break;
        }
        case ST_WHILE: {
            int l_cond = new_label(g), l_end = new_label(g);
            if (F->loop_top >= 64) die_compile(g->file, s->line, "loop nesting too deep (max 64)");
            F->break_labels[F->loop_top] = l_end;
            F->cont_labels[F->loop_top] = l_cond;
            F->loop_top++;
            bind_label(g, l_cond);
            gen_jump_if_false(F, s->u.whiles.cond, l_end);
            gen_block(F, s->u.whiles.body, s->u.whiles.n);
            jmp_label(g, l_cond);
            bind_label(g, l_end);
            F->loop_top--;
            break;
        }
        case ST_CYCLE_N: {
            int slot = alloc_temp(F);
            int l_loop = new_label(g), l_step = new_label(g), l_end = new_label(g);
            gen_expr(F, s->u.cyclen.count);
            emit_store_slot(g, slot, RAX);
            if (F->loop_top >= 64) die_compile(g->file, s->line, "loop nesting too deep (max 64)");
            F->break_labels[F->loop_top] = l_end;
            F->cont_labels[F->loop_top] = l_step;
            F->loop_top++;
            bind_label(g, l_loop);
            emit_mov_rbp_slot(g, slot, RAX);
            test_r64_r64(g, RAX, RAX);
            jcc_label(g, CC_LE, l_end);
            gen_block(F, s->u.cyclen.body, s->u.cyclen.n);
            bind_label(g, l_step);
            emit_mov_rbp_slot(g, slot, RAX);
            dec_r64(g, RAX);
            emit_store_slot(g, slot, RAX);
            jmp_label(g, l_loop);
            bind_label(g, l_end);
            F->loop_top--;
            break;
        }
        case ST_EACH: {
            int list_slot = alloc_temp(F);
            int idx_slot = alloc_temp(F);
            int l_loop = new_label(g), l_step = new_label(g), l_end = new_label(g);
            gen_expr(F, s->u.each.list);
            mov_r64_r64(g, RDI, RAX);
            call_label(g, g->lbl_rt_list_copy);   /* snapshot copy */
            emit_store_slot(g, list_slot, RAX);
            xor_r32_r32(g, RAX, RAX);
            emit_store_slot(g, idx_slot, RAX);
            if (F->loop_top >= 64) die_compile(g->file, s->line, "loop nesting too deep (max 64)");
            F->break_labels[F->loop_top] = l_end;
            F->cont_labels[F->loop_top] = l_step;
            F->loop_top++;
            bind_label(g, l_loop);
            emit_mov_rbp_slot(g, list_slot, RDI);
            mov_r64_m64(g, RCX, RDI, 0);
            emit_mov_rbp_slot(g, idx_slot, RAX);
            cmp_r64_r64(g, RAX, RCX);
            jcc_label(g, CC_GE, l_end);
            /* value = data[idx] */
            emit_mov_rbp_slot(g, list_slot, RDI);
            mov_r64_m64(g, RDI, RDI, 16);
            emit_mov_rbp_slot(g, idx_slot, RSI);
            mov_r64_midx(g, RDX, RDI, RSI, 8);
            emit_store_slot(g, s->u.each.vslot, RDX);
            if (s->u.each.iname) emit_store_slot(g, s->u.each.islot, RSI);
            gen_block(F, s->u.each.body, s->u.each.n);
            bind_label(g, l_step);
            emit_mov_rbp_slot(g, idx_slot, RAX);
            inc_r64(g, RAX);
            emit_store_slot(g, idx_slot, RAX);
            jmp_label(g, l_loop);
            bind_label(g, l_end);
            F->loop_top--;
            break;
        }
        case ST_BREAK:
            jmp_label(g, F->break_labels[F->loop_top - 1]);
            break;
        case ST_CONTINUE:
            jmp_label(g, F->cont_labels[F->loop_top - 1]);
            break;
        case ST_RETURN:
            gen_expr(F, s->u.ret.e);
            jmp_label(g, F->ret_label);
            break;
        case ST_EXPR:
            gen_expr(F, s->u.expr.e);
            break;
    }
}

static void compile_func(CG *g, Func *fn, int main_entry) {
    FC F = {0};
    F.g = g; F.fn = fn;
    if (main_entry) fn->codelabel = g->lbl_main_entry;  /* pre-allocated */
    else fn->codelabel = new_label(g);
    F.ret_label = new_label(g);

    bind_label(g, fn->codelabel);
    emit8(g, 0x55);                 /* push rbp */
    mov_r64_r64(g, RBP, RSP);
    /* sub rsp, frame (patched after body) */
    rex_force(g, 1, 0, 0, RSP);
    emit8(g, 0x81); modrm(g, 3, 5, RSP);
    F.frame_imm_off = g->clen;
    emit32(g, 0);

    if (!fn->is_script) {
        /* stack depth guard: depth++ ; if depth > 4096 trap */
        int l_ok = new_label(g);
        mov_r64_mabs(g, RAX, D_STACK_DEPTH);
        inc_r64(g, RAX);
        mov_mabs_r64(g, D_STACK_DEPTH, RAX);
        cmp_r64_imm32(g, RAX, 4096);
        jcc_label(g, CC_LE, l_ok);
        emit_trap_always(g, g->msg_stack_overflow);
        bind_label(g, l_ok);
    }

    /* save incoming arguments into param slots (slot order = arg order) */
    static const int argregs[6] = { RDI, RSI, RDX, RCX, R8, R9 };
    for (int p = 0; p < fn->nparams; p++)
        emit_store_slot(g, fn->params[p].slot, argregs[p]);

    /* list parameters are value-copied */
    for (int p = 0; p < fn->nparams; p++) {
        if (fn->params[p].ty == TY_LIST) {
            emit_mov_rbp_slot(g, fn->params[p].slot, RDI);
            call_label(g, g->lbl_rt_list_copy);
            emit_store_slot(g, fn->params[p].slot, RAX);
        }
    }

    /* zero remaining locals (count patched after body).
     * Slot k lives at [rbp - 8*(k+1)], so the first remaining slot
     * (k = nparams) is at rbp - 8*(nparams+1); this also holds for
     * nparams == 0 (first slot 0 is at [rbp-8], never [rbp] itself). */
    mov_r64_r64(g, RAX, RBP);
    sub_r64_imm32(g, RAX, 8 * (fn->nparams + 1));
    int l_zero = new_label(g), l_zdone = new_label(g);
    mov_r64_imm32s(g, RCX, 0);
    F.zero_cnt_imm_off = g->clen - 4;   /* patch the imm32 of 'mov rcx, imm32' */
    bind_label(g, l_zero);
    /* if count == 0 skip; use loop with dec after check */
    test_r64_r64(g, RCX, RCX);
    jcc_label(g, CC_E, l_zdone);
    mov_m64_imm32s(g, RAX, 0, 0);
    sub_r64_imm32(g, RAX, 8);
    dec_r64(g, RCX);
    jmp_label(g, l_zero);
    bind_label(g, l_zdone);

    gen_block(&F, fn->body, fn->nbody);

    /* default return value when falling off the end */
    if (fn->is_script) {
        xor_r32_r32(g, RAX, RAX);
    } else if (fn->ret == TY_INT || fn->ret == TY_BOOL) {
        xor_r32_r32(g, RAX, RAX);
    } else if (fn->ret == TY_STR) {
        mov_r32_data(g, RAX, g->str_empty, 0);
    } else if (fn->ret == TY_LIST) {
        xor_r32_r32(g, RDI, RDI);
        call_label(g, g->lbl_rt_list_new);
    } else {
        xor_r32_r32(g, RAX, RAX);
    }

    bind_label(g, F.ret_label);
    if (!fn->is_script) {
        mov_r64_mabs(g, RCX, D_STACK_DEPTH);
        dec_r64(g, RCX);
        mov_mabs_r64(g, D_STACK_DEPTH, RCX);
    }
    emit8(g, 0xC9);                 /* leave */
    ret(g);

    /* patch prologue frame size and zero count now that nlocals is final */
    int total = fn->nlocals;
    uint32_t frame = (uint32_t)(((size_t)total * 8 + 15) & ~(size_t)15);
    memcpy(g->code + F.frame_imm_off, &frame, 4);
    uint32_t zc = (uint32_t)(total - fn->nparams);
    memcpy(g->code + F.zero_cnt_imm_off, &zc, 4);
}

/* ── program assembly and ELF64 output ────────────────────────────────── */
static void emit_start(CG *g) {
    bind_label(g, g->lbl_start);
    /* mmap(NULL, HEAP_SIZE, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0) */
    xor_r32_r32(g, RDI, RDI);
    mov_r32_imm32(g, RSI, (uint32_t)HEAP_SIZE);
    mov_r32_imm32(g, RDX, 3);
    mov_r32_imm32(g, R10, 0x22);
    mov_r64_imm32s(g, R8, -1);
    xor_r32_r32(g, R9, R9);
    mov_r32_imm32(g, RAX, 9);       /* SYS_mmap */
    syscall_op(g);
    int l_ok = new_label(g);
    cmp_r64_imm32(g, RAX, -4096);
    jcc_label(g, CC_B, l_ok);       /* unsigned: valid addresses are below -4096 */
    emit_trap_always(g, g->msg_oom);
    bind_label(g, l_ok);
    mov_mabs_r64(g, D_HEAP_PTR, RAX);
    mov_r64_r64(g, RCX, RAX);
    add_r64_imm32(g, RCX, (int32_t)HEAP_SIZE);
    mov_mabs_r64(g, D_HEAP_END, RCX);
    mov_r64_imm32s(g, RAX, 1);
    mov_mabs_r64(g, D_STACK_DEPTH, RAX);   /* script frame counts like the VM */
    call_label(g, g->lbl_main_entry);
    mov_r32_imm32(g, RAX, 60);      /* SYS_exit */
    xor_r32_r32(g, RDI, RDI);
    syscall_op(g);
    ud2(g);
}

static void put16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

int compile_elf(Program *prog, const char *input_name,
                uint8_t **out_buf, size_t *out_len) {
    (void)input_name;
    CG g = {0};
    g.file = prog->file;
    g.prog = prog;

    /* reserve runtime globals at data offset 0 */
    data_reserve(&g, D_GLOBALS_SIZE, 8);
    /* startup literals (raw bytes without length prefix) */
    g.lit_lbracket = data_add(&g, "[", 1, 1);
    g.lit_rbracket = data_add(&g, "]", 1, 1);
    g.lit_comma_space = data_add(&g, ", ", 2, 1);
    g.lit_true = data_add(&g, "true", 4, 1);
    g.lit_false = data_add(&g, "false", 5, 1);
    g.lit_newline = data_add(&g, "\n", 1, 1);
    g.lit_space = data_add(&g, " ", 1, 1);
    g.str_empty = intern_string(&g, "", 0);

    /* intern string literals from the AST before data finalization */
    /* (done lazily during codegen via intern_string as well) */

    g.msg_oom = add_message(&g, "bxaot runtime error: out of memory\n");
    g.msg_overflow_add = add_message(&g, "bxaot runtime error: integer overflow in addition\n");
    g.msg_overflow_sub = add_message(&g, "bxaot runtime error: integer overflow in subtraction\n");
    g.msg_overflow_mul = add_message(&g, "bxaot runtime error: integer overflow in multiplication\n");
    g.msg_overflow_neg = add_message(&g, "bxaot runtime error: integer overflow in negation\n");
    g.msg_div_zero = add_message(&g, "bxaot runtime error: division by zero\n");
    g.msg_div_overflow = add_message(&g, "bxaot runtime error: integer overflow in division\n");
    g.msg_mod_overflow = add_message(&g, "bxaot runtime error: integer overflow in modulo\n");
    g.msg_list_oob = add_message(&g, "bxaot runtime error: list index out of range\n");
    g.msg_list_pop_empty = add_message(&g, "bxaot runtime error: list.pop() on empty list\n");
    g.msg_str_oob = add_message(&g, "bxaot runtime error: string index out of range\n");
    g.msg_stack_overflow = add_message(&g, "bxaot runtime error: call stack overflow\n");
    g.msg_breakpoint = add_message(&g, "bxaot runtime error: unreachable\n");

    g.lbl_rt_error = new_label(&g);
    g.lbl_rt_oom = new_label(&g);
    g.lbl_rt_alloc = new_label(&g);
    g.lbl_rt_list_new = new_label(&g);
    g.lbl_rt_list_copy = new_label(&g);
    g.lbl_rt_list_push = new_label(&g);
    g.lbl_rt_list_pop = new_label(&g);
    g.lbl_rt_list_get = new_label(&g);
    g.lbl_rt_list_set = new_label(&g);
    g.lbl_rt_list_eq = new_label(&g);
    g.lbl_rt_str_eq = new_label(&g);
    g.lbl_rt_str_concat = new_label(&g);
    g.lbl_rt_str_get = new_label(&g);
    g.lbl_rt_print_int = new_label(&g);
    g.lbl_rt_print_str = new_label(&g);
    g.lbl_rt_print_bool = new_label(&g);
    g.lbl_rt_print_list = new_label(&g);
    g.lbl_rt_print_space = new_label(&g);
    g.lbl_rt_newline = new_label(&g);
    g.lbl_rt_write_raw = new_label(&g);
    g.lbl_start = new_label(&g);
    g.lbl_main_entry = new_label(&g);

    /* _start must be at code offset 0: emit it first, then runtime, then
     * functions.  _start calls main via a label bound later. */
    emit_start(&g);
    emit_runtime(&g);
    /* Two-pass label allocation for functions so mutual calls resolve. */
    for (int i = 0; i < prog->nfuncs; i++) {
        compile_func(&g, prog->funcs[i], 0);
    }
    compile_func(&g, prog->script, 1);

    if (g.lbl_main_entry < 0) { fprintf(stderr, "bxaot: internal: no main\n"); return -1; }

    /* Resolve code-relative fixups (all labels must be bound now). */
    for (int i = 0; i < g.nfix; i++) {
        Fixup *f = &g.fix[i];
        if (f->kind == FIX_REL32) {
            if (f->target < 0 || f->target >= g.nlab || g.lab[f->target] < 0) {
                fprintf(stderr, "bxaot: internal: unresolved label %d\n", f->target);
                exit(BXAOT_EXIT_COMPILE);
            }
            int32_t rel = (int32_t)g.lab[f->target] - (int32_t)(f->at + 4);
            memcpy(g.code + f->at, &rel, 4);
        }
    }

    /* Layout: headers (0..0x1000) | code (0x1000..) | align | data */
    size_t code_foff = CODE_FOFF;
    size_t code_end = code_foff + g.clen;
    size_t data_foff = (code_end + 0xfff) & ~(size_t)0xfff;
    if (data_foff == code_end && g.dlen > 0) { /* already aligned fine */ }
    uint64_t data_vaddr = ELF_BASE + data_foff;
    uint64_t code_vaddr = ELF_BASE + code_foff;
    if (data_vaddr + g.dlen > 0xFFFFFFFFULL) {
        fprintf(stderr, "bxaot: program too large (addresses must fit in 32 bits)\n");
        return -1;
    }
    /* Patch data-address fixups. */
    for (int i = 0; i < g.nfix; i++) {
        Fixup *f = &g.fix[i];
        if (f->kind == FIX_DATA32) {
            uint32_t v = (uint32_t)(data_vaddr + f->addend);
            memcpy(g.code + f->at, &v, 4);
        }
    }

    size_t total = data_foff + g.dlen;
    uint8_t *img = xcalloc(1, total);
    /* ELF64 header */
    img[0] = 0x7f; img[1] = 'E'; img[2] = 'L'; img[3] = 'F';
    img[4] = 2;     /* 64-bit */
    img[5] = 1;     /* little-endian */
    img[6] = 1;     /* ELF version */
    put16(img + 16, 2);            /* e_type = ET_EXEC */
    put16(img + 18, 62);           /* e_machine = EM_X86_64 */
    put32(img + 20, 1);            /* e_version */
    put64(img + 24, code_vaddr + (uint64_t)g.lab[g.lbl_start]); /* e_entry */
    put64(img + 32, 64);           /* e_phoff */
    put64(img + 40, 0);            /* e_shoff */
    put32(img + 48, 0);            /* e_flags */
    put16(img + 52, 64);           /* e_ehsize */
    put16(img + 54, 56);           /* e_phentsize */
    put16(img + 56, 2);            /* e_phnum */
    put16(img + 58, 0);            /* e_shentsize */
    put16(img + 60, 0);            /* e_shnum */
    put16(img + 62, 0);            /* e_shstrndx */

    /* PHDR 0: RX load (ELF header + code) */
    uint8_t *ph = img + 64;
    put32(ph + 0, 1);              /* PT_LOAD */
    put32(ph + 4, 5);              /* PF_R | PF_X */
    put64(ph + 8, 0);              /* p_offset */
    put64(ph + 16, ELF_BASE);      /* p_vaddr */
    put64(ph + 24, ELF_BASE);      /* p_paddr */
    put64(ph + 32, code_end);      /* p_filesz */
    put64(ph + 40, code_end);      /* p_memsz */
    put64(ph + 48, 0x1000);        /* p_align */
    /* PHDR 1: RW load (data) */
    ph += 56;
    put32(ph + 0, 1);
    put32(ph + 4, 6);              /* PF_R | PF_W */
    put64(ph + 8, data_foff);
    put64(ph + 16, data_vaddr);
    put64(ph + 24, data_vaddr);
    put64(ph + 32, g.dlen);
    put64(ph + 40, g.dlen);
    put64(ph + 48, 0x1000);

    memcpy(img + code_foff, g.code, g.clen);
    if (g.dlen) memcpy(img + data_foff, g.data, g.dlen);

    *out_buf = img;
    *out_len = total;
    return 0;
}

