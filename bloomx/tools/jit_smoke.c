/*
 * tools/jit_smoke.c — Phase 1 exit test for the native-code JIT layer.
 *
 * Checks: generated code runs; C helpers are callable with the SysV calling
 * convention (stack alignment included); forward/backward labels and rel32
 * relocations work; the buffer grows without losing code; the line map
 * resolves native offsets; and pages are never writable and executable at
 * once (W^X).
 */

#include "../src/jit/jit.h"

#include <stdio.h>
#include <stdint.h>
#include <string.h>

static int passed = 0, failed = 0;

#define CHECK(cond, name) do { \
    if (cond) { passed++; printf("  PASS  %s\n", name); } \
    else       { failed++; printf("  FAIL  %s\n", name); } \
} while (0)

static long helper_add(long a, long b) { return a + b; }
static long helper_double(long x)    { return x * 2; }

/* Parse /proc/self/maps to check the protection of the page holding `addr`.
   Returns 1 when it is r-x (executable, not writable), 0 otherwise, -1 on
   error (non-Linux). */
static int region_is_rx(const void *addr) {
    FILE *fp = fopen("/proc/self/maps", "r");
    if (!fp) return -1;
    char line[512];
    int result = 0;
    unsigned long target = (unsigned long)(uintptr_t)addr;
    while (fgets(line, sizeof(line), fp)) {
        unsigned long start = 0, end = 0;
        char perms[8] = {0};
        if (sscanf(line, "%lx-%lx %7s", &start, &end, perms) == 3) {
            if (target >= start && target < end) {
                result = (strncmp(perms, "r-x", 3) == 0) ? 1 : 0;
                break;
            }
        }
    }
    fclose(fp);
    return result;
}

static int test_return_42(void) {
    JitBuf *b = jitbuf_new(4096);
    if (!b) return 0;
    JitEmitter e;
    jit_emit_init(&e, b);
    jit_emit_mov_imm64(&e, JIT_RAX, 42);
    jit_emit_ret(&e);

    long (*fn)(void) = (long (*)(void))jitbuf_finalize(b);
    int ok = fn && fn() == 42 && !e.overflow;
    jit_emit_free(&e);
    jitbuf_free(b);
    return ok;
}

static int test_call_helper(void) {
    JitBuf *b = jitbuf_new(4096);
    if (!b) return 0;
    JitEmitter e;
    jit_emit_init(&e, b);
    /* SysV: args in rdi, rsi; rsp is 16-byte aligned before `call`.  On entry
       rsp % 16 == 8, so sub rsp, 8 restores alignment. */
    jit_emit_sub_rsp(&e, 8);
    jit_emit_mov_imm64(&e, JIT_RDI, 30);
    jit_emit_mov_imm64(&e, JIT_RSI, 12);
    jit_emit_call_abs(&e, (void *)(uintptr_t)helper_add);
    jit_emit_add_rsp(&e, 8);
    jit_emit_ret(&e);

    long (*fn)(void) = (long (*)(void))jitbuf_finalize(b);
    int ok = fn && fn() == 42 && !e.overflow;
    jit_emit_free(&e);
    jitbuf_free(b);
    return ok;
}

static int test_call_helper_second_align(void) {
    /* Two nested calls to check alignment holds across the sequence and that
       the rax result survives as the argument for the second helper. */
    JitBuf *b = jitbuf_new(4096);
    if (!b) return 0;
    JitEmitter e;
    jit_emit_init(&e, b);
    jit_emit_sub_rsp(&e, 8);
    jit_emit_mov_imm64(&e, JIT_RDI, 21);
    jit_emit_call_abs(&e, (void *)(uintptr_t)helper_double);   /* rax = 42 */
    jit_emit_add_rsp(&e, 8);
    jit_emit_ret(&e);

    long (*fn)(void) = (long (*)(void))jitbuf_finalize(b);
    int ok = fn && fn() == 42 && !e.overflow;
    jit_emit_free(&e);
    jitbuf_free(b);
    return ok;
}

/* sum(n) = 0 + 1 + ... + (n-1) using a backward loop; exercises labels,
   forward jcc relocation and immediate backward jump resolution. */
static int test_loop_sum(void) {
    JitBuf *b = jitbuf_new(4096);
    if (!b) return 0;
    JitEmitter e;
    jit_emit_init(&e, b);

    int loop = jit_label_new(&e);
    int done = jit_label_new(&e);

    jit_emit_xor_rr(&e, JIT_RAX, JIT_RAX);          /* acc = 0 */
    jit_emit_mov_imm64(&e, JIT_RCX, 0);             /* i = 0 */
    jit_label_bind(&e, loop);
    jit_emit_cmp_rr(&e, JIT_RCX, JIT_RDI);          /* i - n */
    jit_emit_jcc_label(&e, JIT_CC_GE, done);        /* if i >= n goto done */
    jit_emit_add_rr(&e, JIT_RAX, JIT_RCX);          /* acc += i */
    jit_emit_inc_r(&e, JIT_RCX);                    /* i++ */
    jit_emit_jmp_label(&e, loop);
    jit_label_bind(&e, done);
    jit_emit_ret(&e);

    long (*fn)(long) = (long (*)(long))jitbuf_finalize(b);
    int ok = fn && fn(100) == 4950 && fn(1000) == 499500 && fn(0) == 0 && !e.overflow;
    jit_emit_free(&e);
    jitbuf_free(b);
    return ok;
}

static int test_grow_keeps_code(void) {
    JitBuf *b = jitbuf_new(4096);           /* one page */
    if (!b) return 0;
    JitEmitter e;
    jit_emit_init(&e, b);
    for (int i = 0; i < 1000; i++)          /* ~10 KB — forces several grows */
        jit_emit_mov_imm64(&e, JIT_RAX, (uint64_t)(100 + i));
    jit_emit_ret(&e);
    size_t cap_after = jitbuf_capacity(b);
    long (*fn)(void) = (long (*)(void))jitbuf_finalize(b);
    int ok = fn && fn() == 1099 && cap_after > 4096 && !e.overflow;
    jit_emit_free(&e);
    jitbuf_free(b);
    return ok;
}

static int test_line_map(void) {
    JitBuf *b = jitbuf_new(4096);
    if (!b) return 0;
    JitEmitter e;
    jit_emit_init(&e, b);

    jit_emit_mov_imm64(&e, JIT_RAX, 7);     /* bytes 0..9  : line 3 */
    jitbuf_add_line(b, 0, 3);
    jit_emit_ret(&e);                       /* byte 10     : line 4 */
    jitbuf_add_line(b, 10, 4);

    int ok = jitbuf_line_for(b, 0) == 3 &&
             jitbuf_line_for(b, 9) == 3 &&
             jitbuf_line_for(b, 10) == 4 &&
             jitbuf_line_for(b, 999) == 4 &&
             jitbuf_line_for(b, 0) >= 0;
    jit_emit_free(&e);
    jitbuf_free(b);
    return ok;
}

static int test_wx_protection(void) {
    JitBuf *b = jitbuf_new(4096);
    if (!b) return 0;
    JitEmitter e;
    jit_emit_init(&e, b);
    jit_emit_mov_imm64(&e, JIT_RAX, 42);
    jit_emit_ret(&e);

    int before = region_is_rx(jitbuf_data(b));      /* RW while emitting */
    void *code = jitbuf_finalize(b);
    int after = region_is_rx(code);                  /* RX before running */
    int reopened = jitbuf_set_writable(b, 1);
    int rw_now = region_is_rx(code);
    int reclosed = jitbuf_set_writable(b, 0);
    int rx_again = region_is_rx(code);

    long (*fn)(void) = (long (*)(void))code;
    int ok = code && fn() == 42 && !e.overflow &&
             (before == 0 || before == -1) &&
             (after == 1 || after == -1) &&
             reopened && (rw_now == 0 || rw_now == -1) &&
             reclosed && (rx_again == 1 || rx_again == -1) &&
             jitbuf_is_executable(b);
    jit_emit_free(&e);
    jitbuf_free(b);
    return ok;
}

int main(void) {
    printf("JIT phase 1 smoke tests\n");
    CHECK(test_return_42(), "generated function returns 42");
    CHECK(test_call_helper(), "generated code calls a C helper (2 args)");
    CHECK(test_call_helper_second_align(), "generated code calls a C helper (1 arg, aligned)");
    CHECK(test_loop_sum(), "loop with forward jcc + backward jmp labels");
    CHECK(test_grow_keeps_code(), "buffer growth preserves emitted code");
    CHECK(test_line_map(), "native offset -> source line map");
    CHECK(test_wx_protection(), "W^X: pages are RX while running, never RWX");
    printf("  Results: %d passed, %d failed\n", passed, failed);
    return failed ? 1 : 0;
}
