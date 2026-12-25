/*
 * tools/jit_fuzz.c — differential fuzzer: native JIT expressions vs the VM.
 *
 * Generates random expressions over the math subset (and, once enabled,
 * comparisons) with random int/float values (including special values such as
 * 0, -0.0, infinities, NaN and int64 edge values) and checks three things:
 *
 *   1. Direct native run (jit_math_compile_params) must agree with the pure
 *      bytecode VM (g_bx_jit_fastpath = 0) on the value, its type and the
 *      error message.  Expressions the JIT does not handle are counted as
 *      fallbacks, not failures.
 *   2. The same script run through the compiler fast path (OP_JIT_TRY active)
 *      must agree with the pure VM.
 *   3. No crashes, no sanitizer reports (run it under ASan/UBSan too).
 *
 * Usage: jit_fuzz [iterations] [seed]
 */

#include "../src/jit/jit_config.h"
#include "../src/jit/jit_math.h"
#include "../src/jit/jit_runner.h"
#include "../src/vm.h"
#include "../src/error.h"
#include "../src/env.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>

/* ── RNG (xorshift64*) ─────────────────────────────────────────────────────── */

static uint64_t g_rng = 88172645463325252ULL;
static uint64_t rnd(void) {
    uint64_t x = g_rng;
    x ^= x >> 12; x ^= x << 25; x ^= x >> 27;
    g_rng = x;
    return x * 2685821657736338717ULL;
}

/* ── Value pool ────────────────────────────────────────────────────────────── */

static const long long k_ints[] = {
    0, 1, -1, 2, 3, 7, 100, -9999999999LL,
    INT64_MAX, INT64_MIN,
    9007199254740992LL, 9007199254740993LL, -9007199254740993LL,   /* 2^53 ± 1 */
    (1LL << 62), -(1LL << 62), 12345678901234567LL, -12345678901234567LL,
};
static const double k_floats[] = {
    0.0, -0.0, 1.0, -1.0, 0.5, -0.5, 2.5, -2.5, 3.0, -0.25,
    1e308, -1e308, 1e-300, 5e-324, 1.7976931348623157e308,
    INFINITY, -INFINITY, NAN,
    9007199254740992.0, 9007199254740994.0,          /* 2^53, 2^53 + 2 */
    9223372036854775808.0, -9223372036854775808.0,    /* ±2^63 */
    9223372036854774784.0, -9223372036854777856.0,    /* just inside int64 */
};

static BloomValue pick_value(void) {
    int n_int = (int)(sizeof(k_ints) / sizeof(k_ints[0]));
    int n_flt = (int)(sizeof(k_floats) / sizeof(k_floats[0]));
    if ((int)(rnd() % (unsigned)(n_int + n_flt)) < n_int)
        return val_int(k_ints[rnd() % (unsigned)n_int]);
    return val_float(k_floats[rnd() % (unsigned)n_flt]);
}

static void describe(BloomValue v, char *buf, size_t cap) {
    if (v.type == VAL_INT) snprintf(buf, cap, "int %lld", v.i);
    else if (v.type == VAL_FLOAT) {
        if (isnan(v.f)) snprintf(buf, cap, "float nan");
        else if (isinf(v.f)) snprintf(buf, cap, "float %sinf", signbit(v.f) ? "-" : "");
        else snprintf(buf, cap, "float %.17g", v.f);
    }
    else if (v.type == VAL_BOOL) snprintf(buf, cap, "bool %s", v.b ? "true" : "false");
    else if (v.type == VAL_STR) snprintf(buf, cap, "str \"%s\"", v.s ? v.s : "");
    else snprintf(buf, cap, "%s", value_type_name(v.type));
}

/* ── Random expression generator ───────────────────────────────────────────── */

static void append(char *buf, size_t cap, size_t *len, const char *s) {
    size_t n = strlen(s);
    if (*len + n + 1 > cap) n = cap - *len - 1;
    memcpy(buf + *len, s, n);
    *len += n;
    buf[*len] = '\0';
}

static const char *k_arith[] = {" + ", " - ", " * ", " / ", " % "};
static const char *k_cmp[]   = {" == ", " != ", " <| ", " |> ", " <= ", " >= "};
static const char *k_var[]   = {"a", "b", "c"};
static const char *k_ilit[]  = {"0", "1", "2", "7", "100", "9223372036854775807",
                                "9007199254740993", "4611686018427387904"};
static const char *k_flit[]  = {"0.5", "1.5", "2.0", "0.0", "10.0", "1.0e308",
                                "9007199254740992.0", "1.0e-300", "9223372036854775808.0"};

static int g_allow_cmp = 0;

static void gen_expr(char *buf, size_t cap, size_t *len, int depth) {
    unsigned r = (unsigned)(rnd() % 100);
    if (depth <= 0 || r < 30) {
        switch (rnd() % 5) {
            case 0: case 1:
                append(buf, cap, len, k_var[rnd() % 3]);
                break;
            case 2: case 3:
                append(buf, cap, len, k_ilit[rnd() % (sizeof(k_ilit) / sizeof(k_ilit[0]))]);
                break;
            default:
                append(buf, cap, len, k_flit[rnd() % (sizeof(k_flit) / sizeof(k_flit[0]))]);
                break;
        }
        return;
    }
    if (r < 40) {
        append(buf, cap, len, "-(");
        gen_expr(buf, cap, len, depth - 1);
        append(buf, cap, len, ")");
        return;
    }
    if (r < 50) {                               /* int() / float() / str() */
        static const char *conv[] = {"int(", "float(", "str("};
        append(buf, cap, len, conv[rnd() % 3]);
        gen_expr(buf, cap, len, depth - 1);
        append(buf, cap, len, ")");
        return;
    }
    int use_cmp = g_allow_cmp && (rnd() % 100 < 24);
    append(buf, cap, len, "(");
    if (use_cmp) {
        gen_expr(buf, cap, len, depth - 1);
        append(buf, cap, len, k_cmp[rnd() % (sizeof(k_cmp) / sizeof(k_cmp[0]))]);
        gen_expr(buf, cap, len, depth - 1);
    } else {
        gen_expr(buf, cap, len, depth - 1);
        append(buf, cap, len, k_arith[rnd() % (sizeof(k_arith) / sizeof(k_arith[0]))]);
        gen_expr(buf, cap, len, depth - 1);
    }
    append(buf, cap, len, ")");
}

/* Boolean template: comparisons joined by short-circuit and/or, optionally
   negated with not.  The right side may contain a would-be error (e.g. / 0),
   which the VM and the JIT must both skip when the left side decides. */
static void gen_bool_expr(char *buf, size_t cap, size_t *len, int depth) {
    if (depth > 0 && rnd() % 4 == 0) {
        append(buf, cap, len, "not (");
        gen_bool_expr(buf, cap, len, depth - 1);
        append(buf, cap, len, ")");
        return;
    }
    append(buf, cap, len, "(");
    gen_expr(buf, cap, len, 1 + (int)(rnd() % 2));
    append(buf, cap, len, k_cmp[rnd() % (sizeof(k_cmp) / sizeof(k_cmp[0]))]);
    gen_expr(buf, cap, len, 1 + (int)(rnd() % 2));
    append(buf, cap, len, ")");
    while (rnd() % 100 < 55) {
        append(buf, cap, len, (rnd() % 2) ? " and (" : " or (");
        gen_expr(buf, cap, len, 1 + (int)(rnd() % 2));
        append(buf, cap, len, k_cmp[rnd() % (sizeof(k_cmp) / sizeof(k_cmp[0]))]);
        gen_expr(buf, cap, len, 1 + (int)(rnd() % 2));
        append(buf, cap, len, ")");
    }
}

/* ── Evaluators ────────────────────────────────────────────────────────────── */

typedef struct {
    int         is_err;
    int         line;          /* error line (g_bx_last_error_line) */
    char        err[512];
    BloomValue  v;
} EvalResult;

/* Bytecode VM; fastpath=0 forces the pure reference bytecode. */
static void eval_vm(const char *src, const char *const *names, const BloomValue *vals,
                    int nvars, int fastpath, EvalResult *r) {
    memset(r, 0, sizeof(*r));
    r->v = val_none();
    g_bx_jit_fastpath = fastpath;

    Env *env = env_new(NULL);
    env_mark_root(env);
    for (int i = 0; i < nvars; i++) {
        BloomValue c = vals[i];
        env_set_local_move(env, names[i], &c);
    }

    ErrorGuard guard;
    error_guard_push(&guard);
    if (setjmp(guard.jmp) != 0) {
        r->is_err = 1;
        r->line = g_bx_last_error_line;
        snprintf(r->err, sizeof(r->err), "%s", g_bx_last_error);
        error_guard_pop(&guard);
        env_force_free(env);
        return;
    }
    r->v = vm_exec_source(src, env);
    error_guard_pop(&guard);
    env_force_free(env);
}

/* Direct native run.  Returns 1 when the JIT handled the expression. */
static int eval_jit(const char *src, const char *const *names, const BloomValue *vals,
                    int nvars, EvalResult *r) {
    memset(r, 0, sizeof(*r));
    r->v = val_none();

    Lexer *l = lexer_new(src);
    Parser *p = parser_new(l);
    ASTNode *n = parse_expr_public(p);
    parser_free(p);
    lexer_free(l);
    if (!n) return 0;

    JitMathParam params[40];
    if (nvars > 40) { ast_free(n); return 0; }
    for (int i = 0; i < nvars; i++) {
        params[i].name = names[i];
        params[i].list_elem = 0;
        params[i].is_float = (vals[i].type == VAL_FLOAT);
        params[i].is_bool = 0;
        params[i].is_str = 0;
    }
    JitMath *m = jit_math_compile_params(n, params, nvars);
    ast_free(n);
    if (!m) return 0;

    long long argbits[40];
    for (int i = 0; i < nvars; i++) {
        if (vals[i].type == VAL_FLOAT) memcpy(&argbits[i], &vals[i].f, 8);
        else argbits[i] = vals[i].i;
    }
    long long outbits = 0;
    const char *msg = NULL;
    int eline = 0;
    int rc = jit_math_run_args_line(m, argbits, &outbits, &msg, &eline);
    if (rc) {
        r->is_err = 1;
        r->line = eline;
        snprintf(r->err, sizeof(r->err), "%s", msg ? msg : "");
    } else if (jit_math_is_float(m)) {
        double d;
        memcpy(&d, &outbits, 8);
        r->v = val_float(d);
    } else if (jit_math_is_bool(m)) {
        r->v = val_bool(outbits != 0);
    } else if (jit_math_is_str(m)) {
        char *s = (char *)(uintptr_t)outbits;
        r->v = val_str(s ? s : "");
        free(s);
    } else {
        r->v = val_int(outbits);
    }
    jit_math_free(m);
    return 1;
}

static int same_float(double a, double b) {
    if (isnan(a) && isnan(b)) return 1;
    if (a == 0.0 && b == 0.0) return signbit(a) == signbit(b);
    return a == b;
}

static int same_value(BloomValue a, BloomValue b) {
    if (a.type != b.type) return 0;
    if (a.type == VAL_INT)   return a.i == b.i;
    if (a.type == VAL_FLOAT) return same_float(a.f, b.f);
    if (a.type == VAL_BOOL)  return (a.b != 0) == (b.b != 0);
    if (a.type == VAL_STR)   return strcmp(a.s ? a.s : "", b.s ? b.s : "") == 0;
    return 1;
}

/* Returns 1 when both agree, 0 otherwise (fills `why`). */
static int agree(const EvalResult *a, const EvalResult *b, char *why, size_t cap) {
    if (a->is_err != b->is_err) {
        snprintf(why, cap, "error mismatch: '%s' vs '%s'",
                 a->is_err ? a->err : "<value>", b->is_err ? b->err : "<value>");
        return 0;
    }
    if (a->is_err) {
        if (strcmp(a->err, b->err) != 0) {
            snprintf(why, cap, "error text: '%s' vs '%s'", a->err, b->err);
            return 0;
        }
        if (a->line != b->line) {
            snprintf(why, cap, "error line: %d vs %d", a->line, b->line);
            return 0;
        }
        return 1;
    }
    if (!same_value(a->v, b->v)) {
        char da[64], db[64];
        describe(a->v, da, sizeof(da));
        describe(b->v, db, sizeof(db));
        snprintf(why, cap, "value: %s vs %s", da, db);
        return 0;
    }
    return 1;
}

int main(int argc, char **argv) {
    int iterations = (argc > 1) ? atoi(argv[1]) : 20000;
    if (argc > 2) g_rng = (uint64_t)strtoull(argv[2], NULL, 10) | 1ULL;

    g_bx_error_print_suppress = 1;

    int checked = 0, fallback = 0, jit_errors = 0, jit_ok = 0;
    int fails = 0, shown = 0;

    char src[4096];
    static char many_names[40][8];
    const char *many_ptrs[40];
    for (int i = 0; i < 40; i++) {
        snprintf(many_names[i], sizeof(many_names[i]), "v%d", i);
        many_ptrs[i] = many_names[i];
    }
    for (int it = 0; it < iterations; it++) {
        size_t len = 0;
        src[0] = '\0';
        g_allow_cmp = (it % 3 == 0);

        BloomValue vals[40];
        const char *const *names = k_var;
        int nvars = 3;
        int many = 0;

        if (it % 6 == 5) {
            /* Many-variable template: 9..34 variables, chained with random
               arithmetic / comparisons (covers the >8 parameter limit and
               parameter offsets past the disp8 range; >32 must fall back). */
            many = 1;
            nvars = 9 + (int)(rnd() % 26);
            names = many_ptrs;
            for (int i = 0; i < nvars; i++) vals[i] = pick_value();
            int use_cmp = (rnd() % 4 == 0);
            for (int i = 0; i < nvars; i++) {
                if (i) append(src, sizeof(src), &len, use_cmp && i == nvars - 1
                              ? k_cmp[rnd() % (sizeof(k_cmp) / sizeof(k_cmp[0]))]
                              : k_arith[rnd() % (sizeof(k_arith) / sizeof(k_arith[0]))]);
                if (rnd() % 3 == 0)
                    append(src, sizeof(src), &len, k_ilit[rnd() % (sizeof(k_ilit) / sizeof(k_ilit[0]))]);
                else
                    append(src, sizeof(src), &len, many_ptrs[i]);
            }
        } else if (it % 7 == 1) {
            /* Boolean template: short-circuit and/or/not over comparisons. */
            gen_bool_expr(src, sizeof(src), &len, 1 + (int)(rnd() % 2));
            for (int i = 0; i < 3; i++) vals[i] = pick_value();
        } else {
            gen_expr(src, sizeof(src), &len, 1 + (int)(rnd() % 4));
            for (int i = 0; i < 3; i++) vals[i] = pick_value();
            if (it % 5 == 2) {
                /* Multi-line template: break after random operators.  Every
                   binary in gen_expr is "( L op R )" and the parser accepts
                   a newline after an operator inside parentheses. */
                static const char *ops[] = {
                    " + ", " - ", " * ", " / ", " % ",
                    " == ", " != ", " <| ", " |> ", " <= ", " >= "
                };
                char ml[4096];
                size_t ml_len = 0;
                const char *p0 = src;
                ml[0] = '\0';
                while (*p0) {
                    int hit = 0;
                    for (size_t k = 0; k < sizeof(ops) / sizeof(ops[0]); k++) {
                        size_t ol = strlen(ops[k]);
                        if (strncmp(p0, ops[k], ol) == 0) {
                            char tmp[16];
                            snprintf(tmp, sizeof(tmp), "%.*s\n", (int)(ol - 1), ops[k]);
                            append(ml, sizeof(ml), &ml_len, tmp);
                            p0 += ol;
                            hit = 1;
                            break;
                        }
                    }
                    if (!hit) {
                        char one[2] = { *p0, '\0' };
                        append(ml, sizeof(ml), &ml_len, one);
                        p0++;
                    }
                }
                snprintf(src, sizeof(src), "%s", ml);
            }
        }

        static EvalResult ref, jr, integ;
        eval_vm(src, names, vals, nvars, 0, &ref);      /* pure bytecode VM */

        int handled = eval_jit(src, names, vals, nvars, &jr);
        if (many && nvars > JIT_MAX_PARAMS && handled) {
            fails++;
            if (shown++ < 10) printf("JIT COMPILED >%d VARS: %s\n", JIT_MAX_PARAMS, src);
        }
        if (handled) {
            checked++;
            if (jr.is_err) jit_errors++; else jit_ok++;
            char why[256];
            if (!agree(&jr, &ref, why, sizeof(why))) {
                fails++;
                if (shown++ < 10) {
                    char va[64], vb[64], vc[64];
                    describe(vals[0], va, sizeof(va));
                    describe(vals[1], vb, sizeof(vb));
                    describe(vals[2], vc, sizeof(vc));
                    printf("JIT MISMATCH: %s\n  a=%s b=%s c=%s\n  %s\n",
                           src, va, vb, vc, why);
                }
            }
            value_drop(&jr.v);
        } else {
            fallback++;
        }

        /* Compiler fast path (OP_JIT_TRY) vs pure VM. */
        eval_vm(src, names, vals, nvars, 1, &integ);
        char why2[256];
        if (!agree(&integ, &ref, why2, sizeof(why2))) {
            fails++;
            if (shown++ < 10)
                printf("FASTPATH MISMATCH: %s\n  %s\n", src, why2);
        }
        value_drop(&integ.v);
        value_drop(&ref.v);
    }

    printf("jit_fuzz: %d iterations, %d jit-checked (%d values, %d errors), "
           "%d fallback, %d mismatches\n",
           iterations, checked, jit_ok, jit_errors, fallback, fails);
    return fails ? 1 : 0;
}
