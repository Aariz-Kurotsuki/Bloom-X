/*
 * tools/jit_math_test.c — differential test for the "normal math" JIT.
 *
 * Every expression is compiled two ways:
 *   - native x86-64 code through jit_math_compile()
 *   - to bytecode and run on the reference VM (vm_exec_source)
 * and the results (value, type, or error text) must agree.
 */

#include "../src/jit/jit_math.h"
#include "../src/jit/jit_runner.h"
#include "../src/vm.h"
#include "../src/error.h"
#include "../src/env.h"

#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <math.h>

static int passed = 0, failed = 0;

/* ── VM reference evaluation ───────────────────────────────────────────────── */

static int vm_eval(const char *src, BloomValue *out, char *errbuf, size_t errcap) {
    Env *env = env_new(NULL);
    env_mark_root(env);
    ErrorGuard guard;
    error_guard_push(&guard);
    if (setjmp(guard.jmp) != 0) {
        snprintf(errbuf, errcap, "%s", g_bx_last_error);
        error_guard_pop(&guard);
        env_force_free(env);          /* released even when the VM unwinds */
        return 1;
    }
    BloomValue v = vm_exec_source(src, env);
    env_force_free(env);
    error_guard_pop(&guard);
    *out = v;
    return 0;
}


static ASTNode *parse_expr_or_die_local(const char *src) {
    Lexer *l = lexer_new(src);
    Parser *p = parser_new(l);
    ASTNode *n = parse_expr_public(p);
    parser_free(p);
    lexer_free(l);
    if (!n) { printf("  FAIL  parse: %s\n", src); exit(1); }
    return n;
}

/* ── Per-expression check ──────────────────────────────────────────────────── */

static void check_expr(const char *src) {
    Lexer *volatile l = NULL;
    Parser *volatile p = NULL;
    ASTNode *volatile node = NULL;

    ErrorGuard guard;
    error_guard_push(&guard);
    if (setjmp(guard.jmp) != 0) {
        error_guard_pop(&guard);
        printf("  FAIL  %-46s (parse error: %s)\n", src, g_bx_last_error);
        failed++;
        return;
    }
    l = lexer_new(src);
    g_last_lexer = (Lexer *)l;
    p = parser_new((Lexer *)l);
    node = parse_expr_public((Parser *)p);
    g_last_lexer = NULL;
    error_guard_pop(&guard);

    JitMath *m = jit_math_compile((ASTNode *)node);
    ast_free((ASTNode *)node);
    parser_free((Parser *)p);
    lexer_free((Lexer *)l);
    if (!m) {
        printf("  FAIL  %-46s (jit_math_compile returned NULL)\n", src);
        failed++;
        return;
    }

    /* Native run. */
    int     jit_err = 0;
    int     jit_float = jit_math_is_float(m);
    int     jit_bool  = jit_math_is_bool(m);
    int     jit_str   = jit_math_is_str(m);
    long long ji = 0;
    double  jf = 0.0;
    char   *jstr = NULL;
    long long bits = 0;
    const char *jmsg = NULL;
    int     jline = 0;
    jit_err = jit_math_run_args_line(m, NULL, &bits, &jmsg, &jline);
    if (!jit_err) {
        if (jit_float) { memcpy(&jf, &bits, sizeof(jf)); ji = 0; }
        else if (jit_str) { jstr = (char *)(uintptr_t)bits; ji = 0; }
        else ji = bits;
    }
    jit_math_free(m);

    /* Reference run. */
    BloomValue v;
    v.type = VAL_NONE;
    char errbuf[512];
    errbuf[0] = '\0';
    int vm_err = vm_eval(src, &v, errbuf, sizeof(errbuf));

    if (jit_err || vm_err) {
        if (!(jit_err && vm_err)) {
            printf("  FAIL  %-46s (jit_err=%d [%s] vm_err=%d [%s])\n", src,
                   jit_err, jmsg ? jmsg : "", vm_err, errbuf);
            failed++;
        } else if (!strstr(errbuf, jmsg)) {
            printf("  FAIL  %-46s (error mismatch: jit='%s' vm='%s')\n", src, jmsg, errbuf);
            failed++;
        } else {
            passed++;
            printf("  PASS  %-46s = error: %s\n", src, jmsg);
        }
        if (!vm_err) value_drop(&v);
        bx_free(jstr);        /* JIT str results are bx_ blocks */
        return;
    }

    int ok = 0;
    if (jit_float) {
        ok = (v.type == VAL_FLOAT) && (v.f == jf || (v.f == 0.0 && jf == 0.0 && signbit(v.f) == signbit(jf)));
    } else if (jit_bool) {
        ok = (v.type == VAL_BOOL) && ((v.b != 0) == (ji != 0));
    } else if (jit_str) {
        ok = (v.type == VAL_STR) && jstr && strcmp(v.s ? v.s : "", jstr) == 0;
    } else {
        ok = (v.type == VAL_INT) && (v.i == ji);
    }
    if (ok) {
        passed++;
        if (jit_float) printf("  PASS  %-46s = %.17g\n", src, jf);
        else if (jit_bool) printf("  PASS  %-46s = %s\n", src, ji ? "true" : "false");
        else if (jit_str) printf("  PASS  %-46s = str(\"%s\")\n", src, jstr);
        else           printf("  PASS  %-46s = %lld\n", src, ji);
    } else {
        failed++;
        printf("  FAIL  %-46s (jit type=%s value=%s vs vm type=%s)\n", src,
               jit_float ? "float" : jit_str ? "string" : "int", "see above",
               value_type_name(v.type));
    }
    value_drop(&v);
    bx_free(jstr);
}

static void check_unsupported(const char *src) {
    Lexer *l = lexer_new(src);
    Parser *p = parser_new(l);
    ASTNode *node = parse_expr_public(p);
    JitMath *m = jit_math_compile(node);
    if (m) {
        printf("  FAIL  %-46s (expected unsupported, got native code)\n", src);
        jit_math_free(m);
        failed++;
    } else {
        printf("  PASS  %-46s (falls back to VM)\n", src);
        passed++;
    }
    ast_free(node);
    parser_free(p);
    lexer_free(l);
}

/* ── Runner (middle man) tests ─────────────────────────────────────────────── */

static void check_runner(void) {
    Env *env = env_new(NULL);
    env_mark_root(env);

    ASTNode *e = parse_expr_or_die_local("a * b + c");
    JitRunner *r = jit_runner_new(e);
    if (!r) { printf("  FAIL  runner: a*b+c rejected\n"); failed++; goto out; }

    /* all int */
    BloomValue va = val_int(2), vb = val_int(3), vc = val_int(4), out = val_none();
    env_set_local_move(env, "a", &va); env_set_local_move(env, "b", &vb); env_set_local_move(env, "c", &vc);
    int rc = jit_runner_eval(r, env, &out);
    int ok = (rc == JIT_RUN_OK && out.type == VAL_INT && out.i == 10 &&
              jit_runner_last_was_jit(r) && jit_runner_spec_count(r) == 1);
    printf("  %s  runner: a*b+c ints -> 10 (native)\n", ok ? "PASS" : "FAIL");
    if (ok) passed++; else failed++;
    value_drop(&out);

    /* one float: new specialization, float result; 2.5*3+4 = 11.5 */
    va = val_float(2.5);
    env_set_local_move(env, "a", &va);
    out = val_none();
    rc = jit_runner_eval(r, env, &out);
    ok = (rc == JIT_RUN_OK && out.type == VAL_FLOAT && out.f == 11.5 &&
          jit_runner_spec_count(r) == 2);
    printf("  %s  runner: a*b+c with a=2.5 -> 11.5 (new specialization)\n", ok ? "PASS" : "FAIL");
    if (ok) passed++; else failed++;
    value_drop(&out);
    jit_runner_free(r);

    /* division by zero -> JIT_RUN_ERROR with the VM message */
    ast_free(e);
    e = parse_expr_or_die_local("a / b");
    r = jit_runner_new(e);
    va = val_int(1);
    BloomValue vz = val_int(0);
    env_set_local_move(env, "a", &va); env_set_local_move(env, "b", &vz);
    rc = jit_runner_eval(r, env, &out);
    ok = (rc == JIT_RUN_ERROR && strcmp(jit_runner_error(r), "division by zero") == 0);
    printf("  %s  runner: a/b with b=0 -> runtime error 'division by zero'\n", ok ? "PASS" : "FAIL");
    if (ok) passed++; else failed++;
    jit_runner_free(r);
    ast_free(e);

    /* undefined variable -> fallback (VM reports it) */
    e = parse_expr_or_die_local("missing + 1");
    r = jit_runner_new(e);
    rc = jit_runner_eval(r, env, &out);
    ok = (rc == JIT_RUN_FALLBACK);
    printf("  %s  runner: undefined variable -> fallback\n", ok ? "PASS" : "FAIL");
    if (ok) passed++; else failed++;
    jit_runner_free(r);
    ast_free(e);

    /* '%' with a float operand -> native error, same text as the VM (A5) */
    e = parse_expr_or_die_local("a % b");
    r = jit_runner_new(e);
    BloomValue vf = val_float(2.0);
    env_set_local_move(env, "a", &vf);
    rc = jit_runner_eval(r, env, &out);
    ok = (rc == JIT_RUN_ERROR && strcmp(jit_runner_error(r), "'%' requires integers") == 0);
    printf("  %s  runner: float %% -> native error\n", ok ? "PASS" : "FAIL");
    if (ok) passed++; else failed++;
    jit_runner_free(r);
    ast_free(e);

    /* non-numeric value -> fallback */
    e = parse_expr_or_die_local("a + 1");
    r = jit_runner_new(e);
    BloomValue vs = val_str("hi");
    env_set_local_move(env, "a", &vs);
    rc = jit_runner_eval(r, env, &out);
    ok = (rc == JIT_RUN_FALLBACK);
    printf("  %s  runner: string value -> fallback\n", ok ? "PASS" : "FAIL");
    if (ok) passed++; else failed++;
    jit_runner_free(r);
    ast_free(e);

    /* cache stays correct when the scope grows (resize moves the arrays) */
    e = parse_expr_or_die_local("a * b + c");
    r = jit_runner_new(e);
    BloomValue c2 = val_int(2), c3 = val_int(2), c4 = val_int(3);
    env_set_local_move(env, "a", &c2); env_set_local_move(env, "b", &c3); env_set_local_move(env, "c", &c4);
    out = val_none();
    rc = jit_runner_eval(r, env, &out);           /* warms the cache: 2*2+3 = 7 */
    ok = (rc == JIT_RUN_OK && out.type == VAL_INT && out.i == 7);
    value_drop(&out);
    for (int i = 0; i < 40; i++) {                /* force several env resizes */
        char nm[16];
        snprintf(nm, sizeof(nm), "pad_%d", i);
        BloomValue vp = val_int(i);
        env_set_local_move(env, nm, &vp);
    }
    c2 = val_int(5); c3 = val_int(6); c4 = val_int(7);
    env_set_local_move(env, "a", &c2); env_set_local_move(env, "b", &c3); env_set_local_move(env, "c", &c4);
    out = val_none();
    rc = jit_runner_eval(r, env, &out);           /* 5*6+7 = 37 after resize */
    ok = ok && rc == JIT_RUN_OK && out.type == VAL_INT && out.i == 37;
    printf("  %s  runner: cache survives scope growth (resize)\n", ok ? "PASS" : "FAIL");
    if (ok) passed++; else failed++;
    value_drop(&out);
    jit_runner_free(r);
    ast_free(e);

    /* variable found through the parent scope chain still resolves */
    Env *child = env_new(env);
    child->root = 1;
    e = parse_expr_or_die_local("a + b");
    r = jit_runner_new(e);
    BloomValue pa = val_int(10), pb = val_int(4);
    env_set_local_move(env, "a", &pa);
    env_set_local_move(child, "b", &pb);
    out = val_none();
    rc = jit_runner_eval(r, child, &out);
    ok = (rc == JIT_RUN_OK && out.type == VAL_INT && out.i == 14);
    printf("  %s  runner: parent-scope variable resolves (a + b = 14)\n", ok ? "PASS" : "FAIL");
    if (ok) passed++; else failed++;
    value_drop(&out);
    jit_runner_free(r);
    ast_free(e);
    env_force_free(child);

    /* NaN divisor is not a division by zero (only z == 0.0 is) */
    e = parse_expr_or_die_local("a / b");
    r = jit_runner_new(e);
    BloomValue vone = val_float(1.0), vnan = val_float(NAN);
    env_set_local_move(env, "a", &vone);
    env_set_local_move(env, "b", &vnan);
    out = val_none();
    rc = jit_runner_eval(r, env, &out);
    ok = (rc == JIT_RUN_OK && out.type == VAL_FLOAT && out.f != out.f);
    printf("  %s  runner: 1.0 / NaN -> NaN (not 'division by zero')\n", ok ? "PASS" : "FAIL");
    if (ok) passed++; else failed++;
    value_drop(&out);
    jit_runner_free(r);
    ast_free(e);

    /* comparisons: runner handles them and returns a bool */
    e = parse_expr_or_die_local("a <| b");
    r = jit_runner_new(e);
    BloomValue q1 = val_int(2), q2 = val_int(7);
    env_set_local_move(env, "a", &q1); env_set_local_move(env, "b", &q2);
    out = val_none();
    rc = jit_runner_eval(r, env, &out);
    ok = (rc == JIT_RUN_OK && out.type == VAL_BOOL && out.b == 1 && jit_runner_last_was_jit(r));
    printf("  %s  runner: a <| b with ints -> bool true (native)\n", ok ? "PASS" : "FAIL");
    if (ok) passed++; else failed++;
    value_drop(&out);
    jit_runner_free(r);
    ast_free(e);

    /* comparison on non-numeric values -> fallback (VM decides) */
    e = parse_expr_or_die_local("a == b");
    r = jit_runner_new(e);
    ok = (r != NULL);
    BloomValue s1 = val_str("x"), s2 = val_str("x");
    env_set_local_move(env, "a", &s1); env_set_local_move(env, "b", &s2);
    if (r) {
        rc = jit_runner_eval(r, env, &out);
        ok = ok && rc == JIT_RUN_FALLBACK;
    }
    printf("  %s  runner: string == string -> fallback\n", ok ? "PASS" : "FAIL");
    if (ok) passed++; else failed++;
    jit_runner_free(r);
    ast_free(e);

out:
    env_force_free(env);
}

/* ── A1: more than 8 variables (param offsets beyond the disp8 range) ─────── */

static void check_many_params(void) {
    static const int counts[] = { 9, 16, 17, 20, 24, 32 };
    printf("\nMany-parameter expressions (JIT_MAX_PARAMS = %d)\n", JIT_MAX_PARAMS);

    for (size_t ci = 0; ci < sizeof(counts) / sizeof(counts[0]); ci++) {
        int n = counts[ci];
        char src[2048];
        size_t len = 0;
        for (int i = 0; i < n; i++)
            len += (size_t)snprintf(src + len, sizeof(src) - len, "%sv%d", i ? " + " : "", i);

        Lexer *l = lexer_new(src);
        Parser *p = parser_new(l);
        ASTNode *node = parse_expr_public(p);
        parser_free(p);
        lexer_free(l);

        JitMathParam params[64];
        memset(params, 0, sizeof(params));
        Env *env = env_new(NULL);
        env_mark_root(env);
        long long expected = 0;
        for (int i = 0; i < n; i++) {
            static char names[64][8];
            snprintf(names[i], sizeof(names[i]), "v%d", i);
            params[i].name = names[i];
            params[i].list_elem = 0;
            params[i].is_float = 0;
            params[i].is_bool = 0;
            BloomValue v = val_int(i + 1);
            env_set_local_move(env, names[i], &v);
            expected += (i + 1);
        }
        JitMath *m = jit_math_compile_params(node, params, n);
        int ok = 0;
        if (m) {
            long long got = 0;
            const char *msg = NULL;
            long long args[64];
            for (int i = 0; i < n; i++) args[i] = i + 1;
            int rc = jit_math_run_args(m, args, &got, &msg);
            ok = (rc == 0 && got == expected);
            jit_math_free(m);
        }
        /* VM reference on the same expression */
        BloomValue vv = vm_exec_source(src, env);
        ok = ok && vv.type == VAL_INT && vv.i == expected;
        if (vv.type == VAL_INT) value_drop(&vv);
        ast_free(node);
        env_force_free(env);
        printf("  %s  %d variables: sum = %lld%s\n", ok ? "PASS" : "FAIL", n, expected,
               ok ? "" : " (MISMATCH)");
        if (ok) passed++; else failed++;
    }

    /* mixed int/float at offsets past 127 (exercises the movsd disp32 path) */
    {
        const char *src = "v0 * 0.5 + v20 + v31";
        Lexer *l = lexer_new(src);
        Parser *p = parser_new(l);
        ASTNode *node = parse_expr_public(p);
        parser_free(p);
        lexer_free(l);
        JitMathParam params[32];
        static char names[32][8];
        for (int i = 0; i < 32; i++) {
            snprintf(names[i], sizeof(names[i]), "v%d", i);
            params[i].name = names[i];
            params[i].list_elem = 0;
            params[i].is_float = (i == 0);
            params[i].is_bool = 0;
            params[i].is_str = 0;
        }
        JitMath *m = jit_math_compile_params(node, params, 32);
        int ok = 0;
        if (m) {
            long long args[32];
            memset(args, 0, sizeof(args));
            double d = 4.0;
            memcpy(&args[0], &d, sizeof(d));
            args[20] = 100;
            args[31] = 1000;
            long long bits = 0;
            const char *msg = NULL;
            int rc = jit_math_run_args(m, args, &bits, &msg);
            double out = 0;
            memcpy(&out, &bits, sizeof(out));
            ok = (rc == 0 && jit_math_is_float(m) && out == 1102.0);
            jit_math_free(m);
        }
        ast_free(node);
        printf("  %s  float params at offsets > 127: v0*0.5 + v20 + v31 = 1102\n",
               ok ? "PASS" : "FAIL");
        if (ok) passed++; else failed++;
    }

    /* beyond the limit: must be declined (VM handles it) */
    {
        char src[2048];
        size_t len = 0;
        for (int i = 0; i < JIT_MAX_PARAMS + 1; i++)
            len += (size_t)snprintf(src + len, sizeof(src) - len, "%sv%d", i ? " + " : "", i);
        Lexer *l = lexer_new(src);
        Parser *p = parser_new(l);
        ASTNode *node = parse_expr_public(p);
        parser_free(p);
        lexer_free(l);
        JitMathParam params[64];
        memset(params, 0, sizeof(params));
        static char names[64][8];
        for (int i = 0; i < JIT_MAX_PARAMS + 1; i++) {
            snprintf(names[i], sizeof(names[i]), "v%d", i);
            params[i].name = names[i];
            params[i].list_elem = 0;
            params[i].is_float = 0;
            params[i].is_bool = 0;
        }
        JitMath *m = jit_math_compile_params(node, params, JIT_MAX_PARAMS + 1);
        int ok = (m == NULL);
        if (m) jit_math_free(m);
        ast_free(node);
        printf("  %s  %d variables -> declined (fallback to VM)\n",
               ok ? "PASS" : "FAIL", JIT_MAX_PARAMS + 1);
        if (ok) passed++; else failed++;
    }
}

int main(void) {
    /* Suppress VM error printing; parse/runtime errors are caught here. */
    g_bx_error_print_suppress = 1;

    printf("JIT math differential tests (native vs bytecode VM)\n");

    static const char *exprs[] = {
        /* integers */
        "42",
        "-7",
        "1 + 2 * 3",
        "(2 + 3) * 4 - 1",
        "100 / 7",
        "100 % 7",
        "-100 / 7",
        "-100 % 7",
        "2 * (3 + 4) * (5 - 1)",
        "9223372036854775807 + 0",
        "-9223372036854775807",
        /* overflowing int math: errors, caught and compared */
        "9223372036854775807 + 1",
        "-9223372036854775807 - 2",
        "9223372036854775807 * 2",
        "(-9223372036854775807 - 1) / -1",
        "(-9223372036854775807 - 1) % -1",
        "7 / 0",
        "7 % 0",
        /* A4: booleans, truthiness, bool errors */
        "true",
        "false",
        "not true",
        "not 0",
        "not 7",
        "not 2.5",
        "not 0.0",
        "true == false",
        "true != false",
        "(1 <| 2) == (2 <| 3)",
        "(1 <| 2) != (2 <| 3)",
        "(1 <| 2) + 1",
        "1 + (1 <| 2)",
        "true + false",
        "true + 1",
        "true <| false",
        "-true",
        "true * 2.5",
        "(1 == 1) + (1 == 1)",
        /* A5: % on non-integers raises the VM's error natively */
        "1 % 2.0",
        "2.5 % 2.5",
        "-7.5 % 2.0",
        "true % false",
        "true % 2",
        "2.5 % true",
        /* floats */
        "1.5",
        "1.5 + 2.25",
        "1.0 / 4",
        "3 * 0.5",
        "-(2.5 - 4.0)",
        "10 - 2.5 * 4",
        "1 + 2.5",
        "2.5 * 3",
        "(1.5 + 0.5) / 2",
        "0.1 + 0.2",
        "7 / 2.0",
        "7.0 / 0",
        "1 / 0.0",
        /* builtin numeric conversions, int/float/str of numbers */
        "int(2.9)",
        "int(-2.9)",
        "int(3)",
        "int(9223372036854775807.0)",
        "int(1e30)",
        "float(3)",
        "float(-7)",
        "float(2.5)",
        "float(3) / 2",
        "float(int(2.9)) + 0.25",
        "int(float(7))",
        "int(1.5) + int(2.5)",
        "str(0)",
        "str(42)",
        "str(-9223372036854775807 - 1)",
        "str(2.5)",
        "str(0.1 + 0.2)",
        "str(1.0 / 3)",
        "str(float(3))",
        "str(int(2.75))",
        "str(int(9.99) + 1)",
        "int(2.5 * 4) == 10",
        "float(1 + 2) <| 3.5",
    };

    for (size_t i = 0; i < sizeof(exprs) / sizeof(exprs[0]); i++)
        check_expr(exprs[i]);

    /* Not in the math subset yet: compiler must decline, VM handles them. */
    check_unsupported("x + 1");
    check_unsupported("\"a\" + \"b\"");
    check_unsupported("1 == \"a\"");
    /* bool-vs-numeric == / != is "not equal" in the VM, never an error */
    check_unsupported("true == 1");
    check_unsupported("true != 1");
    /* Polish 2: and/or return the deciding operand for same-type numeric or
       bool operands (differential vs VM); mixed and string forms decline. */
    check_expr("1 and 2");
    check_expr("0 and 2");
    check_expr("0 or 5");
    check_expr("0.0 or 0.5");
    check_expr("1.5 and 2.5");
    check_expr("true or false");
    check_unsupported("\"a\" or \"b\"");
    check_unsupported("true and 1");
    check_unsupported("1 or 2.0");
    /* conversions: string/bool arguments stay on the VM */
    check_unsupported("int(\"12\")");
    check_unsupported("float(\"1.5\")");
    check_unsupported("str(\"x\")");
    check_unsupported("int(true)");
    check_unsupported("float(false)");
    check_unsupported("not str(1)");
    check_unsupported("str(1) + \"x\"");
    check_unsupported("int(str(5))");
    check_unsupported("str(str(5))");
    check_unsupported("str(1) == str(1)");
    check_unsupported("-str(1)");
    check_unsupported("str(1) % 2");

    printf("\nRunner (middle man) tests\n");
    check_runner();

    check_many_params();

    printf("  Results: %d passed, %d failed\n", passed, failed);
    return failed ? 1 : 0;
}
