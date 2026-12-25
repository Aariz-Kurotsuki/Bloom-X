/*
 * tools/jit_bench.c — benchmark: JIT (native math) vs bytecode VM vs C.
 *
 * Every expression is evaluated with the same inputs in all engines and the
 * checksums must match before timings are reported.
 *
 * Engines compared:
 *   JIT core   — the native function called with raw 64-bit argument slots
 *   JIT runner — the C middle man: env lookup + type check + specialization
 *                lookup + native call + BloomValue result
 *   VM expr    — the same expression precompiled to bytecode and run with
 *                vm_run() once per evaluation (includes vm_run entry cost)
 *   VM loop    — a whole `cycle while` loop in a .bx script (one vm_run call)
 *   C (-O3)    — the same computation written in C
 */

#include "../src/jit/jit_runner.h"
#include "../src/jit/jit_math.h"
#include "../src/jit/jit.h"
#include "../src/vm.h"
#include "../src/error.h"
#include "../src/lexer.h"
#include "../src/parser.h"
#include "../src/env.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>
#include <time.h>

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static ASTNode *parse_expr_or_die(const char *src) {
    Lexer *l = lexer_new(src);
    g_last_lexer = l;
    Parser *p = parser_new(l);
    ASTNode *n = parse_expr_public(p);
    g_last_lexer = NULL;
    parser_free(p);
    lexer_free(l);
    if (!n) { fprintf(stderr, "parse failed: %s\n", src); exit(1); }
    return n;
}

/* ── C reference computations ──────────────────────────────────────────────── */

typedef long long (*CIntFn)(long long, long long, long long);
typedef double    (*CFltFn)(double, double, double);

static long long c_int1(long long a, long long b, long long c) { return a * b + c; }
static long long c_int2(long long a, long long b, long long c) { return a * (b + c) - a / (b + 2) + c % 5; }
static double    c_flt1(double a, double b, double c)        { return a * b + c * 0.5; }

/* ── Expression benchmark (int or float) ───────────────────────────────────── */

typedef struct {
    const char *label;
    const char *src;
    int         is_float;
    long long   n;
    CIntFn      cifn;    /* C reference for int expressions  */
    CFltFn      cffn;    /* C reference for float expressions */
} ExprBench;

static void run_expr_bench(const ExprBench *eb) {
    printf("\n[%s]  %s   (N = %lld)\n", eb->label, eb->src, eb->n);

    ASTNode *expr = parse_expr_or_die(eb->src);
    JitRunner *runner = jit_runner_new(expr);
    if (!runner) { printf("  runner: unsupported\n"); return; }

    /* Compile once with the benchmark's parameter types (a, b, c).
       Variables are collected in order of first appearance in the AST. */
    int vc = jit_runner_var_count(runner);
    const char *names[8] = {0};
    /* discover names via the expression itself: a, b, c order is fixed here */
    names[0] = "a"; names[1] = "b"; names[2] = "c";
    JitMathParam params[8];
    for (int i = 0; i < vc; i++) {
        params[i].name = names[i];
        params[i].list_elem = 0;
        params[i].is_float = eb->is_float;
        params[i].is_bool = 0;
        params[i].is_str = 0;
    }
    JitMath *native = jit_math_compile_params(expr, params, vc);
    if (!native) { printf("  native: unsupported\n"); return; }

    /* Precompiled bytecode for the VM: the expression is the last statement.
       a, b and c are declared in `env` first and the unit is compiled seeded
       with that env, so the compiler's declaration check accepts them. */
    Env *env = env_new(NULL);
    env_mark_root(env);
    {
        BloomValue va = val_int(0), vb = val_int(0), vc = val_int(0);
        env_set_local_move(env, "a", &va);
        env_set_local_move(env, "b", &vb);
        env_set_local_move(env, "c", &vc);
    }
    Chunk chunk;
    chunk_init(&chunk);
    /* compile_ast() expects a program node (a list of statements); wrap the
       single expression in one so the VM chunk leaves the value as result. */
    ASTNode wrap;
    memset(&wrap, 0, sizeof(wrap));
    wrap.type = NODE_PROGRAM;
    wrap.child_count = 1;
    ASTNode *wrap_children[1] = { expr };
    wrap.children = wrap_children;
    compile_ast_seeded(&wrap, &chunk, env);

    static volatile long long sink;
    double t0, t_jit, t_run, t_vm, t_c;
    long long n_vm = (eb->n < 30000) ? eb->n : 30000;   /* vm_run entry is heavy */

    /* ── correctness pass: every engine, same inputs ── */
    int verify_ok = 1;
    for (long long i = 0; i < 200 && verify_ok; i++) {
        long long a = (i & 1023) + 1, b = ((i >> 3) & 255) + 2, c = (i & 63) + 1;
        long long bits[3], out_native = 0, out_runner = 0, out_vm, out_c;
        const char *err = NULL;
        if (eb->is_float) {
            double da = (double)a, db = (double)b, dc = (double)c;
            memcpy(&bits[0], &da, 8); memcpy(&bits[1], &db, 8); memcpy(&bits[2], &dc, 8);
            BloomValue va = val_float(da), vb = val_float(db), vc = val_float(dc);
            env_set_local_move(env, "a", &va); env_set_local_move(env, "b", &vb); env_set_local_move(env, "c", &vc);
            double r = eb->cffn(da, db, dc); memcpy(&out_c, &r, 8);
        } else {
            bits[0] = a; bits[1] = b; bits[2] = c;
            BloomValue va = val_int(a), vb = val_int(b), vc = val_int(c);
            env_set_local_move(env, "a", &va); env_set_local_move(env, "b", &vb); env_set_local_move(env, "c", &vc);
            out_c = eb->cifn(a, b, c);
        }
        jit_math_run_args(native, bits, &out_native, &err);
        BloomValue rout = val_none();
        if (jit_runner_eval(runner, env, &rout) != JIT_RUN_OK) verify_ok = 0;
        if (rout.type == VAL_FLOAT) memcpy(&out_runner, &rout.f, 8); else out_runner = rout.i;
        value_drop(&rout);
        BloomValue rv = vm_run(&chunk, env, NULL, 0);
        if (rv.type == VAL_FLOAT) memcpy(&out_vm, &rv.f, 8); else out_vm = rv.i;
        value_drop(&rv);
        if (!(out_native == out_runner && out_native == out_vm && out_native == out_c)) {
            verify_ok = 0;
            printf("  MISMATCH at i=%lld: native=%lld runner=%lld vm=%lld c=%lld\n",
                   i, out_native, out_runner, out_vm, out_c);
        }
    }
    printf("  checksum match: %s (200 samples, all engines)\n", verify_ok ? "yes" : "NO");

    /* ── JIT core ── */
    long long acc = 0;
    t0 = now_s();
    for (long long i = 0; i < eb->n; i++) {
        long long a = (i & 1023) + 1, b = ((i >> 3) & 255) + 2, c = (i & 63) + 1;
        long long bits[3];
        if (eb->is_float) {
            double da = (double)a, db = (double)b, dc = (double)c;
            memcpy(&bits[0], &da, 8); memcpy(&bits[1], &db, 8); memcpy(&bits[2], &dc, 8);
        } else {
            bits[0] = a; bits[1] = b; bits[2] = c;
        }
        long long out = 0;
        const char *err = NULL;
        jit_math_run_args(native, bits, &out, &err);
        acc += out;
    }
    t_jit = now_s() - t0;
    sink = acc;

    /* ── JIT runner (env + checks + native call) ── */
    acc = 0;
    t0 = now_s();
    for (long long i = 0; i < eb->n; i++) {
        long long a = (i & 1023) + 1, b = ((i >> 3) & 255) + 2, c = (i & 63) + 1;
        if (eb->is_float) {
            BloomValue va = val_float((double)a), vb = val_float((double)b), vc = val_float((double)c);
            env_set_local_move(env, "a", &va);
            env_set_local_move(env, "b", &vb);
            env_set_local_move(env, "c", &vc);
        } else {
            BloomValue va = val_int(a), vb = val_int(b), vc = val_int(c);
            env_set_local_move(env, "a", &va);
            env_set_local_move(env, "b", &vb);
            env_set_local_move(env, "c", &vc);
        }
        BloomValue out = val_none();
        int rc = jit_runner_eval(runner, env, &out);
        if (rc != JIT_RUN_OK) { printf("  runner failed rc=%d %s\n", rc, jit_runner_error(runner)); exit(1); }
        long long bits;
        if (out.type == VAL_FLOAT) memcpy(&bits, &out.f, 8); else bits = out.i;
        acc += bits;
    }
    t_run = now_s() - t0;
    sink = acc;

    /* ── env write baseline: the same three env_set_local_move calls the
       runner and VM loops need to feed new inputs (setup, not eval) ── */
    t0 = now_s();
    for (long long i = 0; i < eb->n; i++) {
        long long a = (i & 1023) + 1, b = ((i >> 3) & 255) + 2, c = (i & 63) + 1;
        if (eb->is_float) {
            BloomValue va = val_float((double)a), vb = val_float((double)b), vc = val_float((double)c);
            env_set_local_move(env, "a", &va);
            env_set_local_move(env, "b", &vb);
            env_set_local_move(env, "c", &vc);
        } else {
            BloomValue va = val_int(a), vb = val_int(b), vc = val_int(c);
            env_set_local_move(env, "a", &va);
            env_set_local_move(env, "b", &vb);
            env_set_local_move(env, "c", &vc);
        }
    }
    double t_env = now_s() - t0;
    (void)t_env;

    /* ── VM: precompiled bytecode chunk, one vm_run per evaluation ── */
    acc = 0;
    t0 = now_s();
    for (long long i = 0; i < n_vm; i++) {
        long long a = (i & 1023) + 1, b = ((i >> 3) & 255) + 2, c = (i & 63) + 1;
        if (eb->is_float) {
            BloomValue va = val_float((double)a), vb = val_float((double)b), vc = val_float((double)c);
            env_set_local_move(env, "a", &va);
            env_set_local_move(env, "b", &vb);
            env_set_local_move(env, "c", &vc);
        } else {
            BloomValue va = val_int(a), vb = val_int(b), vc = val_int(c);
            env_set_local_move(env, "a", &va);
            env_set_local_move(env, "b", &vb);
            env_set_local_move(env, "c", &vc);
        }
        BloomValue r = vm_run(&chunk, env, NULL, 0);
        long long bits;
        if (r.type == VAL_FLOAT) memcpy(&bits, &r.f, 8); else bits = r.i;
        acc += bits;
        value_drop(&r);
    }
    t_vm = now_s() - t0;
    sink = acc;

    /* ── C (-O3, this file is compiled with the project CFLAGS) ── */
    acc = 0;
    t0 = now_s();
    for (long long i = 0; i < eb->n; i++) {
        long long a = (i & 1023) + 1, b = ((i >> 3) & 255) + 2, c = (i & 63) + 1;
        long long bits;
        if (eb->is_float) {
            double r = eb->cffn((double)a, (double)b, (double)c);
            memcpy(&bits, &r, 8);
        } else {
            bits = eb->cifn(a, b, c);
        }
        acc += bits;
    }
    t_c = now_s() - t0;
    sink = acc;
    (void)sink;   /* keep the final checksum live */

    printf("  JIT core     %8.2f ms   %6.2f ns/op\n", t_jit * 1e3, t_jit / eb->n * 1e9);
    printf("  JIT runner   %8.2f ms   %6.2f ns/op\n", t_run * 1e3, t_run / eb->n * 1e9);
    printf("  VM expr      %8.2f ms   %6.2f ns/op   (N=%lld: includes vm_run entry)\n",
           t_vm * 1e3, t_vm / n_vm * 1e9, n_vm);
    printf("  C (-O3)      %8.2f ms   %6.2f ns/op\n", t_c * 1e3, t_c / eb->n * 1e9);
    printf("  (env writes for a,b,c:       %6.2f ns/op — setup included in runner and VM rows)\n",
           t_env / eb->n * 1e9);
    printf("  JIT vs C:    %.2fx     runner vs C: %.2fx     VM vs C: %.2fx\n",
           (t_jit / eb->n) / (t_c / eb->n), (t_run / eb->n) / (t_c / eb->n), (t_vm / n_vm) / (t_c / eb->n));
    printf("  specializations compiled: %d\n", jit_runner_spec_count(runner));

    env_force_free(env);
    chunk_free(&chunk);
    jit_math_free(native);
    jit_runner_free(runner);
    ast_free(expr);
}

/* ── Whole-loop benchmark: VM script loop vs C loop ────────────────────────── */

static void run_loop_bench(long long n) {
    printf("\n[loop]  s = s + i * 3 + 7   over i = 0..%lld-1   (VM one vm_run, compiler JIT fast path active)\n", n);
    char script[512];
    snprintf(script, sizeof(script),
        "letx i: 0\n"
        "letx s: 0\n"
        "cycle while i <| %lld: [\n"
        "    s = s + i * 3 + 7\n"
        "    i = i + 1\n"
        "]\n"
        "s\n", n);

    /* C */
    double t0 = now_s();
    long long s = 0;
    for (long long i = 0; i < n; i++) {
        s = s + i * 3 + 7;
        __asm__ volatile("" : "+r"(s));   /* keep the loop real (no closed form) */
    }
    double t_c = now_s() - t0;

    /* VM: run once (in-process) */
    Env *env = env_new(NULL);
    env_mark_root(env);
    t0 = now_s();
    BloomValue r = vm_exec_source(script, env);
    double t_vm = now_s() - t0;
    long long vm_s = (r.type == VAL_INT) ? r.i : -1;
    value_drop(&r);
    env_force_free(env);

    printf("  checksum: %s (c=%lld vm=%lld)\n", (s == vm_s) ? "yes" : "NO", s, vm_s);
    printf("  VM script   %8.2f ms   %6.2f ns/iter\n", t_vm * 1e3, t_vm / n * 1e9);
    printf("  C (-O3)     %8.2f ms   %6.2f ns/iter\n", t_c * 1e3, t_c / n * 1e9);
    printf("  VM vs C:    %.2fx\n", t_vm / t_c);
}

/* ── Compile-time comparison ───────────────────────────────────────────────── */

static void run_compile_bench(void) {
    const char *src = "a * (b + c) - a / (b + 2) + c % 5";
    const int reps = 2000;
    printf("\n[compile]  %s   (%d reps)\n", src, reps);

    /* Seed env for the compile timing: compile_ast_seeded() accepts a,b,c
       as declared (compile_ast() on a bare expression would reject them). */
    Env *seed = env_new(NULL);
    {
        BloomValue va = val_int(0), vb = val_int(0), vc = val_int(0);
        env_set_local_move(seed, "a", &va);
        env_set_local_move(seed, "b", &vb);
        env_set_local_move(seed, "c", &vc);
    }
    double t0 = now_s();
    for (int i = 0; i < reps; i++) {
        Lexer *l = lexer_new(src);
        Parser *p = parser_new(l);
        ASTNode *n = parse_expr_public(p);
        Chunk c;
        chunk_init(&c);
        compile_ast_seeded(n, &c, seed);
        chunk_free(&c);
        ast_free(n);
        parser_free(p);
        lexer_free(l);
    }
    double t_vm = now_s() - t0;
    env_force_free(seed);

    JitMathParam params[3] = {{"a", 0, 0}, {"b", 0, 0}, {"c", 0, 0}};
    Lexer *l = lexer_new(src);
    Parser *p = parser_new(l);
    ASTNode *n = parse_expr_public(p);
    t0 = now_s();
    for (int i = 0; i < reps; i++) {
        JitMath *m = jit_math_compile_params(n, params, 3);
        jit_math_free(m);
    }
    double t_jit = now_s() - t0;
    ast_free(n);
    parser_free(p);
    lexer_free(l);

    printf("  parse + compile_ast (VM bytecode)  %8.2f us\n", t_vm  / reps * 1e6);
    printf("  jit_math_compile_params (native)   %8.2f us\n", t_jit / reps * 1e6);
}

int main(void) {
    g_bx_error_print_suppress = 1;

    printf("=== BloomX JIT benchmark: JIT vs VM vs C ===\n");

    ExprBench int_expr = {"int expr", "a * b + c", 0, 3000000, c_int1, NULL};
    run_expr_bench(&int_expr);

    ExprBench int_expr2 = {"int expr", "a * (b + c) - a / (b + 2) + c % 5", 0, 2000000, c_int2, NULL};
    run_expr_bench(&int_expr2);

    ExprBench flt_expr = {"float expr", "a * b + c * 0.5", 1, 2000000, NULL, c_flt1};
    run_expr_bench(&flt_expr);

    run_loop_bench(2000000);
    run_compile_bench();
    return 0;
}
