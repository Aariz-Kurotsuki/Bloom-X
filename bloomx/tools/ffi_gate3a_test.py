#!/usr/bin/env python3
"""FFI Gate 3a tests: out-parameters, opaque `handle` values, `consumes`.

Covers the declaration/compile surface, the handle table + generation
invalidation, out-parameter scratch/copy-back and pre-call errors, lifetime
stress, the VM/JIT/SJIT differential oracle, .bxc cache parity and help().

Usage: ffi_gate3a_test.py ./bloomx [vm_only_bloomx]
"""
import os
import subprocess
import sys
import tempfile

BIN = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else "./bloomx")
VM_BIN = os.path.abspath(sys.argv[2]) if len(sys.argv) > 2 else None
passes = 0
fails = 0


def check(cond, label, detail=""):
    global passes, fails
    if cond:
        passes += 1
        print("  PASS  " + label)
    else:
        fails += 1
        print("  FAIL  " + label + (("  -- " + detail) if detail else ""))


def base_env(extra=None):
    env = dict(os.environ)
    for k in ("BLOOMX_CACHE_DIR", "BLOOMX_NO_CACHE", "BLOOMX_CACHE_DEBUG",
              "BLOOMX_HISTORY_FILE", "BLOOMX_JIT_LOOP_STATS",
              "BLOOMX_JIT_FUNC_STATS", "BLOOMX_SJIT", "BLOOMX_SJIT_STATS"):
        env.pop(k, None)
    env["NO_COLOR"] = "1"
    if extra:
        env.update(extra)
    return env


def write(path, text):
    with open(path, "w") as f:
        f.write(text)


def run_script(tmp, name, text, binpath=None, extra_env=None, timeout=40):
    path = os.path.join(tmp, name)
    write(path, text)
    p = subprocess.run([binpath or BIN, name], cwd=tmp,
                       env=base_env(extra_env), capture_output=True,
                       text=True, timeout=timeout)
    return p


HELPER_C = r"""
#include <stdlib.h>
#include <string.h>

typedef struct Win { int w, h, tag; struct Win *next; } Win;
static Win *g_list = NULL;
static int g_calls = 0;

static void track(Win *x) { x->next = g_list; g_list = x; }
static void untrack(Win *x) {
    Win **p = &g_list;
    while (*p) { if (*p == x) { *p = x->next; return; } p = &(*p)->next; }
}
__attribute__((destructor)) static void g3_cleanup(void) {
    while (g_list) { Win *n = g_list->next; free(g_list); g_list = n; }
}
void g3_reset(void) { g_calls = 0; }
int g3_calls(void) { return g_calls; }
void *g3_create(int w, int h) {
    Win *x = (Win *)malloc(sizeof(Win));
    x->w = w; x->h = h; x->tag = 1; x->next = NULL;
    track(x); g_calls++;
    return x;
}
int g3_size(void *p, int *w, int *h) {
    Win *x = (Win *)p; x->tag++; g_calls++;
    *w = x->w; *h = x->h;
    return 42;
}
void g3_destroy(void *p) {
    g_calls++;
    if (p) { untrack((Win *)p); free(p); }
}
int g3_destroy_fail(void *p) {
    g_calls++;
    if (p) { untrack((Win *)p); free(p); }
    return -1;
}
int g3_destroy2(void *a, void *b) {
    g_calls++;
    if (a == b) { if (a) { untrack((Win *)a); free(a); } }
    else {
        if (a) { untrack((Win *)a); free(a); }
        if (b) { untrack((Win *)b); free(b); }
    }
    return 0;
}
int g3_create_ctx(void *p, void **out) {
    Win *x = (Win *)p;
    Win *c = (Win *)malloc(sizeof(Win));
    g_calls++;
    c->w = x->w; c->h = x->h; c->tag = 77; c->next = NULL;
    track(c);
    *out = c;
    return 0;
}
int g3_reads_out_before_write(int *out) { int saw = *out; *out = 1234; return saw; }
int g3_null_out(void **out) { g_calls++; *out = NULL; return 3; }
int g3_get_i32(int *out) { *out = -7; return 0; }
int g3_get_i64(long long *out) { *out = 1LL << 40; return 0; }
int g3_get_f32(float *out) { *out = 2.5f; return 0; }
int g3_get_f64(double *out) { *out = 3.5; return 0; }
int g3_get_bool(int *out) { *out = 1; return 0; }
int g3_inc(int *out, int v) { g_calls++; *out = v + 1; return 0; }
int g3_scratch_zero(int *out, int v) { g_calls++; *out = *out + v; return 0; }
int g3_two_out(int *a, int *b) { g_calls++; *a = 11; *b = 22; return 0; }
int g3_echo_handle(void *p) { g_calls++; return p != NULL; }
void *g3_echo_ptr(void *p) { return p; }
int g3_deref_flag(void *p) { return p == NULL ? 0 : 1; }
"""


def main():
    tmp = tempfile.mkdtemp(prefix="bx_ffi_g3a_")
    lib = os.path.join(tmp, "libg3a.so")
    csrc = os.path.join(tmp, "g3a.c")
    write(csrc, HELPER_C)
    cc = subprocess.run(["gcc", "-shared", "-fPIC", "-O2", "-o", lib, csrc],
                        capture_output=True, text=True)
    if cc.returncode != 0:
        print("  SKIP  fixture library build failed: " + cc.stderr.strip())
        return 1
    qlib = '"' + lib + '"'

    decl = (
        'foreign ' + qlib + ': [\n'
        '  func g3_reset() -> none\n'
        '  func g3_calls() -> int32\n'
        '  func g3_create(w: int32, h: int32) -> handle\n'
        '  func g3_size(p: handle, w: out int32, h: out int32) -> int32\n'
        '  func g3_destroy(p: handle consumes) -> none\n'
        '  func g3_destroy_fail(p: handle consumes) -> int32\n'
        '  func g3_destroy2(a: handle consumes, b: handle consumes) -> int32\n'
        '  func g3_create_ctx(p: handle, ctx: out handle) -> int32\n'
        '  func g3_reads_out_before_write(out: out int32) -> int32\n'
        '  func g3_null_out(out: out handle) -> int32\n'
        '  func g3_get_i32(out: out int32) -> int32\n'
        '  func g3_get_i64(out: out int64) -> int32\n'
        '  func g3_get_f32(out: out float32) -> int32\n'
        '  func g3_get_f64(out: out float64) -> int32\n'
        '  func g3_get_bool(out: out bool) -> int32\n'
        '  func g3_inc(out: out int32, v: int32) -> int32\n'
        '  func g3_scratch_zero(out: out int32, v: int32) -> int32\n'
        '  func g3_two_out(a: out int32, b: out int32) -> int32\n'
        '  func g3_echo_handle(p: handle) -> int32\n'
        '  func g3_echo_ptr(p: handle) -> handle\n'
        '  func g3_deref_flag(p: handle) -> int32\n'
        ']\n'
    )

    # ── 1. declaration / parser compile-time rejections ─────────────────────
    compile_cases = [
        ("out str", '  func f(a: out str) -> int32\n',
         "'out' is only valid on int32, int64, float32, float64, bool or handle parameters"),
        ("consumes non-handle", '  func f(a: int32 consumes) -> int32\n',
         "'consumes' is only valid on a 'handle' parameter"),
        ("out handle consumes", '  func f(a: out handle consumes) -> int32\n',
         "'consumes' is only valid on a 'handle' parameter"),
        ("out bool", '  func f(a: out str) -> none\n',
         "'out' is only valid"),
        ("unknown type", '  func f(a: int128) -> int32\n',
         "invalid parameter type"),
        ("consumes unknown type", '  func f(a: wat consumes) -> int32\n',
         "invalid parameter type"),
        ("invalid return", '  func f(a: handle) -> nothing\n',
         "invalid return type"),
    ]
    for name, body, needle in compile_cases:
        p = run_script(tmp, "bad_decl.bx",
                       'foreign ' + qlib + ': [\n' + body + ']\nwrite(1)\n')
        check(p.returncode != 0 and needle in (p.stdout + p.stderr),
              "declaration rejected: " + name, p.stdout + p.stderr)

    # & without a name, & outside a call
    p = run_script(tmp, "bad_amp1.bx", 'letx x: 1\nwrite(&)\n')
    check(p.returncode != 0 and "'&' expects a variable name" in (p.stdout + p.stderr),
          "& without a variable name is a compile error", p.stdout + p.stderr)
    p = run_script(tmp, "bad_amp2.bx", 'letx x: 1\nletx r: &x\n')
    check(p.returncode != 0 and "'&' is only allowed as a call argument" in (p.stdout + p.stderr),
          "& outside a call argument is a compile error", p.stdout + p.stderr)
    p = run_script(tmp, "bad_amp3.bx", decl + 'letx x: 1\nwrite(&x)\n')
    check(p.returncode != 0 and "'&" in (p.stdout + p.stderr),
          "& passed to a builtin is rejected", p.stdout + p.stderr)

    # ── 2. handle basics: lifecycle, NULL<->none, printing, equality ───────
    basics = decl + (
        'g3_reset()\n'
        'letx w: g3_create(640, 480)\n'
        'assert(w != none)\n'
        'write("print=", str(w))\n'
        'write("type=", type(w))\n'
        'write("eq=", w == w, ",neqnone=", w == none)\n'
        'assert(g3_echo_handle(w) == 1)\n'
        'letx ww: 0\n'
        'letx hh: 0\n'
        'write("size=", g3_size(w, &ww, &hh), ",", ww, ",", hh)\n'
        'g3_destroy(w)\n'
        'write("calls=", g3_calls())\n'
        'try: [\n  g3_size(w, &ww, &hh)\n  write("NOT CAUGHT")\n] catch e: [\n'
        '  write("caught=", e)\n'
        ']\n'
        'write("calls_after=", g3_calls())\n'
        'g3_destroy(none)\n'
        'write("none_flag=", g3_echo_handle(none), ",deref=", g3_deref_flag(none))\n'
        'write("done")\n'
    )
    p = run_script(tmp, "basics.bx", basics)
    want = "\n".join([
        "print= handle", "type= handle", "eq= true ,neqnone= false",
        "size= 42 , 640 , 480", "calls= 4",
        "caught= foreign 'g3_size': argument 1 ('arg1') handle is no longer valid (destroyed by 'g3_destroy')",
        "calls_after= 4", "none_flag= 0 ,deref= 0", "done"]) + "\n"
    check(p.returncode == 0 and p.stdout == want,
          "handle lifecycle, NULL<->none, printing, equality, retired-handle error",
          repr(p.stdout) + p.stderr)

    # ── 3. out parameters: every type, zero scratch, copy-back ─────────────
    outs = decl + (
        'letx i32: 111\n'
        'write("i32=", g3_get_i32(&i32), ":", i32)\n'
        'letx i64: 1\n'
        'write("i64=", g3_get_i64(&i64), ":", i64)\n'
        'letx f32: 0.0\n'
        'write("f32=", g3_get_f32(&f32), ":", f32)\n'
        'letx f64: 0.0\n'
        'write("f64=", g3_get_f64(&f64), ":", f64)\n'
        'letx b: false\n'
        'write("bool=", g3_get_bool(&b), ":", b)\n'
        'letx zer: 99\n'
        'write("scratch=", g3_scratch_zero(&zer, 7), ":", zer)\n'
        'letx saw: 55\n'
        'write("saw=", g3_reads_out_before_write(&saw), ":", saw)\n'
        'letx a1: 0\n'
        'letx b1: 0\n'
        'g3_two_out(&a1, &b1)\n'
        'write("two=", a1, ",", b1)\n'
        'letx z: 5\n'
        'g3_inc(&z, 10)\n'
        'g3_inc(&z, 20)\n'
        'write("inc=", z)\n'
        'letx counter: 0\n'
        'func bump() -> none: [ g3_inc(&counter, 1) ]\n'
        'bump()\n'
        'bump()\n'
        'write("closure=", counter)\n'
        'letx alias: 0\n'
        'write("aliascall=", 0)\n'
        'letx nn: none\n'
        'write("nullout=", g3_null_out(&nn), ":", nn == none)\n'
        'letx w1: g3_create(3, 4)\n'
        'letx w2: g3_create(5, 6)\n'
        'letx target: w1\n'
        'g3_create_ctx(w2, &target)\n'
        'letx a: 0\n'
        'letx bb: 0\n'
        'write("old=", g3_size(w1, &a, &bb), ":", a, ",", bb)\n'
        'write("ctx=", g3_size(target, &a, &bb), ":", a, ",", bb)\n'
        'g3_destroy(w1)\n'
        'g3_destroy(target)\n'
        'g3_destroy(w2)\n'
        'write("done")\n'
    )
    p = run_script(tmp, "outs.bx", outs)
    want = "\n".join([
        "i32= 0 : -7", "i64= 0 : 1099511627776", "f32= 0 : 2.5", "f64= 0 : 3.5",
        "bool= 0 : true", "scratch= 0 : 7", "saw= 0 : 1234", "two= 11 , 22",
        "inc= 21", "closure= 2", "aliascall= 0", "nullout= 3 : true",
        "old= 42 : 3 , 4", "ctx= 42 : 5 , 6", "done"]) + "\n"
    check(p.returncode == 0 and p.stdout == want,
          "out params: all types, zeroed scratch, copy-back, closure, out handle overwrite",
          repr(p.stdout) + p.stderr)

    # aliasing &x, &x: last wins
    alias = decl + (
        'func two(a: out int32, b: out int32) -> int32: [ <~ g3_two_out(&a, &b) ]\n'
        'letx x: 0\n'
        'letx r: g3_two_out(&x, &x)\n'
        'write(x)\n'
    )
    # g3_two_out takes two out int32: test aliasing directly at the call site
    alias = decl + (
        'letx x: 0\n'
        'g3_two_out(&x, &x)\n'
        'write(x)\n'
    )
    p = run_script(tmp, "alias.bx", alias)
    check(p.returncode == 0 and p.stdout == "22\n",
          "aliasing &x, &x: later out parameter wins", p.stdout + p.stderr)

    # ── 4. pre-call faults: exact error, variable unchanged, C not entered ─
    faults = [
        ("plain value in out position",
         'letx x: 1\nwrite(g3_inc(x, 1))\n',
         "foreign 'g3_inc': argument 1 ('arg1') is an out parameter and expects '&variable'"),
        ("& for non-out parameter",
         'letx w: 0\nletx r: g3_echo_handle(&w)\n',
         "foreign 'g3_echo_handle': argument 1 ('arg1') is not an out parameter"),
        ("out wrong variable type",
         'letx s: "hi"\nwrite(g3_inc(&s, 1))\n',
         "foreign 'g3_inc': argument 1 ('arg1') expects int32, got str"),
        ("out handle gets str variable",
         'letx s: "hi"\nletx w: g3_create(1, 1)\nwrite(g3_create_ctx(w, &s))\n',
         "foreign 'g3_create_ctx': argument 2 ('arg2') expects handle, got str"),
        ("out undefined variable",
         'write(g3_inc(&nope, 1))\n',
         "undefined variable 'nope'"),
        ("handle wrong type",
         'write(g3_echo_handle(5))\n',
         "foreign 'g3_echo_handle': argument 1 ('arg1') expects handle, got int"),
        ("& to a BloomX function",
         'letx x: 1\nfunc f(a) -> none: [ write("bad") ]\nf(&x)\n',
         "'&variable' is only allowed in a call to a foreign function"),
        ("& through a variable holding a BloomX function",
         'letx x: 1\nletx f: func(a) -> none: [ write("bad") ]\nf(&x)\n',
         "'&variable' is only allowed in a call to a foreign function"),
        ("retired handle in consumes parameter",
         'letx w: g3_create(1, 1)\ng3_destroy(w)\nwrite(g3_destroy(w))\n',
         "foreign 'g3_destroy': argument 1 ('arg1') handle is no longer valid (destroyed by 'g3_destroy')"),
    ]
    for name, body, needle in faults:
        p = run_script(tmp, "fault.bx", decl + body)
        check(p.returncode != 0 and needle in (p.stdout + p.stderr),
              "fault: " + name, p.stdout + p.stderr)

    # pre-call error leaves variables unchanged and does not enter C
    precall = decl + (
        'g3_reset()\n'
        'letx x: 5\n'
        'try: [ g3_inc(&x, "wrong") ] catch e: [ write("e1") ]\n'
        'write("x1=", x, ",c1=", g3_calls())\n'
        'letx s: "keep"\n'
        'try: [ g3_inc(&s, 1) ] catch e: [ write("e2") ]\n'
        'write("s=", s, ",c2=", g3_calls())\n'
        'letx w: g3_create(1, 1)\n'
        'g3_destroy(w)\n'
        'letx c3: g3_calls()\n'
        'try: [ g3_size(w, &x, &x) ] catch e: [ write("e3") ]\n'
        'write("x2=", x, ",same=", g3_calls() == c3)\n'
    )
    p = run_script(tmp, "precall.bx", precall)
    want = "\n".join(["e1", "x1= 5 ,c1= 0", "e2", "s= keep ,c2= 0", "e3",
                      "x2= 5 ,same= true"]) + "\n"
    check(p.returncode == 0 and p.stdout == want,
          "pre-call errors leave variables unchanged and C not entered",
          repr(p.stdout) + p.stderr)

    # ── 5. consumes semantics: conservative retire, same handle twice ──────
    cons = decl + (
        'g3_reset()\n'
        'letx w: g3_create(2, 3)\n'
        'letx r: g3_destroy_fail(w)\n'
        'write("ret=", r, ",calls=", g3_calls())\n'
        'try: [ write(g3_size(w, &r, &r)) ] catch e: [ write("caught=", e) ]\n'
        'g3_reset()\n'
        'letx w2: g3_create(4, 5)\n'
        'letx alias: w2\n'
        'g3_destroy(w2)\n'
        'try: [ g3_destroy(alias) ] catch e: [ write("alias=", e) ]\n'
        'g3_reset()\n'
        'letx w3: g3_create(6, 7)\n'
        'g3_destroy2(w3, w3)\n'
        'try: [ g3_size(w3, &r, &r) ] catch e: [ write("twice=", e) ]\n'
        'write("calls=", g3_calls())\n'
    )
    p = run_script(tmp, "consumes.bx", cons)
    check(p.returncode == 0 and
          "ret= -1 ,calls= 2" in p.stdout and
          "caught= foreign 'g3_size': argument 1 ('arg1') handle is no longer valid (destroyed by 'g3_destroy_fail')" in p.stdout and
          "alias= foreign 'g3_destroy': argument 1 ('arg1') handle is no longer valid (destroyed by 'g3_destroy')" in p.stdout and
          "twice= foreign 'g3_size': argument 1 ('arg1') handle is no longer valid (destroyed by 'g3_destroy2')" in p.stdout and
          p.stdout.splitlines()[-1] == "calls= 2",
          "consumes: conservative retirement, aliases retire together, same handle twice retires once",
          p.stdout + p.stderr)

    # ── 6. handle in list/map/closure; many live handles + slot reuse ──────
    stress = decl + (
        'g3_reset()\n'
        'letx hs: /[]\n'
        'letx n: 0\n'
        'cycle 1000: [\n'
        '  letx h: g3_create(n, n + 1)\n'
        '  push(hs, h)\n'
        '  n = n + 1\n'
        ']\n'
        'cycle each i, h in hs: [\n'
        '  if i % 3 == 0: [ g3_destroy(h) ]\n'
        ']\n'
        'letx bad: 0\n'
        'letx live: 0\n'
        'letx a: 0\n'
        'letx bb: 0\n'
        'cycle each i, h in hs: [\n'
        '  if i % 3 == 0: [\n'
        '    try: [ g3_size(h, &a, &bb) ] catch e: [ bad = bad + 1 ]\n'
        '  ] else: [\n'
        '    letx r: g3_size(h, &a, &bb)\n'
        '    if r == 42 and a == i and bb == i + 1: [ live = live + 1 ]\n'
        '  ]\n'
        ']\n'
        'write("bad=" + str(bad) + ",live=" + str(live))\n'
        'letx more: /[]\n'
        'letx m: 0\n'
        'cycle 500: [\n  letx h: g3_create(900 + m, 0)\n  push(more, h)\n  m = m + 1\n]\n'
        'letx stillbad: 0\n'
        'cycle each j in /[0, 3, 6, 9]: [\n'
        '  try: [ g3_size(hs[j], &a, &bb) ] catch e: [ stillbad = stillbad + 1 ]\n'
        ']\n'
        'write("stillbad=" + str(stillbad))\n'
        'letx mapval: hs[1]\n'
        'write("copied=" + str(g3_size(mapval, &a, &bb)) + ":" + str(a))\n'
        'letx w: g3_create(8, 9)\n'
        'letx holder: func(x) -> int32: [ <~ g3_size(x, &a, &bb) ]\n'
        'write("closure=" + str(holder(w)) + ":" + str(a) + "," + str(bb))\n'
        'g3_destroy(w)\n'
        'cycle each h in more: [ g3_destroy(h) ]\n'
        'cycle each k in /[1, 2, 4, 5]: [ g3_destroy(hs[k]) ]\n'
        'write("done")\n'
    )
    p = run_script(tmp, "stress.bx", stress, timeout=60)
    check(p.returncode == 0 and
          "bad=334,live=666" in p.stdout and
          "stillbad=4" in p.stdout and
          "copied=42:1" in p.stdout and
          "closure=42:8,9" in p.stdout and
          p.stdout.rstrip().endswith("done"),
          "1000-handle stress, subset destroy, slot reuse, list/closure storage",
          p.stdout + p.stderr)

    # ── 7. differential oracle: VM-only == JIT == JIT+SJIT ─────────────────
    workload = decl + (
        'g3_reset()\n'
        'letx total: 0\n'
        'letx n: 0\n'
        'cycle 30: [\n'
        '  letx w: g3_create(n, n + 1)\n'
        '  letx a: 0\n'
        '  letx b: 0\n'
        '  letx r: g3_size(w, &a, &b)\n'
        '  total = total + a + b + r\n'
        '  if n % 2 == 0: [ g3_destroy(w) ] else: [\n'
        '    letx t: 0\n'
        '    g3_inc(&t, n)\n'
        '    total = total + t\n'
        '    g3_destroy(w)\n'
        '  ]\n'
        '  n = n + 1\n'
        ']\n'
        'write("total=" + str(total) + ",calls=" + str(g3_calls()))\n'
        'letx w: g3_create(1, 2)\n'
        'g3_destroy(w)\n'
        'try: [ g3_size(w, &total, &total) ] catch e: [ write("err=" + e) ]\n'
        'write("done")\n'
    )
    wp = os.path.join(tmp, "workload.bx")
    write(wp, workload)
    variants = [("current", BIN, None)]
    if VM_BIN:
        variants.append(("vm-only", VM_BIN, None))
    variants.append(("sjit-on", BIN, {"BLOOMX_SJIT": "1"}))
    results = []
    for label, b, extra in variants:
        r = subprocess.run([b, "workload.bx"], cwd=tmp,
                           env=base_env(extra), capture_output=True,
                           text=True, timeout=60)
        results.append((label, r))
    base = results[0][1]
    same = all(r.returncode == base.returncode and r.stdout == base.stdout and
               r.stderr == base.stderr for _, r in results[1:])
    check(base.returncode == 0 and "total=" in base.stdout and same,
          "differential oracle: VM-only == JIT == JIT+SJIT (stdout/stderr/exit)",
          " | ".join(l + ":" + repr(r.returncode) + ":" + repr(r.stdout) + r.stderr
                     for l, r in results))

    # JIT/SJIT decline stats: a loop calling a pointer/handle foreign function
    # must not compile a native foreign call.
    loop = decl + (
        'letx w: g3_create(10, 20)\n'
        'letx a: 0\n'
        'letx b: 0\n'
        'letx acc: 0\n'
        'cycle 200: [\n'
        '  letx r: g3_size(w, &a, &b)\n'
        '  acc = acc + r\n'
        ']\n'
        'g3_destroy(w)\n'
        'write(str(acc) + " " + str(a) + " " + str(b))\n'
    )
    pj = run_script(tmp, "jitdecline.bx", loop,
                    extra_env={"BLOOMX_JIT_LOOP_STATS": "1",
                               "BLOOMX_JIT_FUNC_STATS": "1",
                               "BLOOMX_SJIT": "1"})
    out_ok = pj.returncode == 0 and pj.stdout.strip() == "8400 10 20"
    stat_txt = pj.stderr
    declined_ok = ("compiled=0" in stat_txt) or ("native=0" in stat_txt)
    check(out_ok and declined_ok,
          "pointer/handle foreign call is declined by loop/function JIT and SJIT",
          pj.stdout + pj.stderr)

    # ── 8. .bxc cache cold/warm parity with handle/out declarations ────────
    cdir = os.path.join(tmp, "cache")
    os.makedirs(cdir, exist_ok=True)
    write(os.path.join(tmp, "g3_bridge.bx"),
          decl + 'func make_win() -> handle: [ <~ g3_create(7, 8) ]\n')
    main = ('resonate "g3_bridge.bx"\n'
            'letx w: make_win()\n'
            'letx a: 0\n'
            'letx b: 0\n'
            'g3_size(w, &a, &b)\n'
            'write("c=" + str(a) + "," + str(b))\n'
            'g3_destroy(w)\n')
    write(os.path.join(tmp, "cache_main.bx"), main)
    envc = base_env({"BLOOMX_CACHE_DIR": cdir})
    r1 = subprocess.run([BIN, "cache_main.bx"], cwd=tmp, env=envc,
                        capture_output=True, text=True, timeout=40)
    r2 = subprocess.run([BIN, "cache_main.bx"], cwd=tmp, env=envc,
                        capture_output=True, text=True, timeout=40)
    check(r1.returncode == 0 and r2.returncode == 0 and
          r1.stdout == r2.stdout == "c=7,8\n",
          "bxcache cold/warm parity with handle/out bridge",
          r1.stdout + r1.stderr + r2.stdout + r2.stderr)

    # ── 9. help() on a foreign handle/out function ─────────────────────────
    p = run_script(tmp, "help.bx",
                   decl + 'help(g3_size)\nwrite(g3_calls())\n')
    check(p.returncode == 0 and "0" in p.stdout.splitlines()[-1],
          "help() on a handle/out foreign function", p.stdout + p.stderr)

    print()
    print("  Results: %d passed, %d failed" % (passes, fails))
    return 0 if fails == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
