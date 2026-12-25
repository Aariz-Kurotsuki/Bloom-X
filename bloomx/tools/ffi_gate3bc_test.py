#!/usr/bin/env python3
"""FFI Gate 3a-2 / 3b / 3c tests: in-pointers, structs, callbacks.

Covers compile-time validation, bind-time shape checks, ABI correctness for
mixed integer/SSE structs (args and returns), in/out struct copy semantics,
pre-call faults (C never entered), callback invocation/arity/error propagation
without unwinding through C, VM/JIT differential output, .bxc cold/warm parity
and an optional ASan/UBSan leak-checked lane.

Usage: ffi_gate3bc_test.py ./bloomx [asan_bloomx]
"""
import os
import subprocess
import sys
import tempfile

BIN = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else "./bloomx")
ASAN_BIN = os.path.abspath(sys.argv[2]) if len(sys.argv) > 2 else None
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


def run_script(tmp, name, text, extra_env=None, timeout=60):
    path = os.path.join(tmp, name)
    write(path, text)
    p = subprocess.run([BIN, name], cwd=tmp, env=base_env(extra_env),
                       capture_output=True, text=True, timeout=timeout)
    return p


FIXTURE_C = r"""
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

typedef struct { int32_t x; int32_t y; } II;
typedef struct { int32_t x; double y; } ID;
typedef struct { double y; int32_t x; } DI;
typedef struct { float a; float b; } FF;
typedef struct { double a; double b; } DD;
typedef struct { int64_t a; int64_t b; } LL;
typedef struct { int32_t a; int32_t b; int32_t c; int32_t d; } I4;
typedef struct { double a; double b; double c; } D3;
typedef struct { bool flag; int32_t v; } BI;

static int g_calls = 0;
static int g_cb_calls = 0;
static int g_after = 0;

int g_calls_fn(void) { return g_calls; }
int g_cb_calls_fn(void) { return g_cb_calls; }
int g_after_fn(void) { return g_after; }
void reset(void) { g_calls = 0; g_cb_calls = 0; g_after = 0; }

II ii_make(int32_t x, int32_t y) { g_calls++; II r = { x, y }; return r; }
int32_t ii_sum(II p) { g_calls++; return p.x + p.y; }
II ii_add(II a, II b) { g_calls++; II r = { a.x + b.x, a.y + b.y }; return r; }
int32_t ii_check_layout(void) { return (int32_t)sizeof(II) * 100 + (int32_t)offsetof(II, y); }

ID id_make(int32_t x, double y) { g_calls++; ID r = { x, y }; return r; }
double id_mix(ID p) { g_calls++; return p.x * 1.5 + p.y; }
ID id_add(ID a, ID b) { g_calls++; ID r = { a.x + b.x, a.y + b.y }; return r; }
int32_t id_check_layout(void) { return (int32_t)sizeof(ID) * 100 + (int32_t)offsetof(ID, y); }

DI di_make(int32_t x, double y) { g_calls++; DI r = { y, x }; return r; }
double di_mix(DI p) { g_calls++; return p.y * 1.5 + p.x; }

FF ff_add(FF a, FF b) { g_calls++; FF r = { a.a + b.a, a.b + b.b }; return r; }
float ff_sum(FF a) { g_calls++; return a.a + a.b; }
DD dd_add(DD a, DD b) { g_calls++; DD r = { a.a + b.a, a.b + b.b }; return r; }
double dd_sum(DD a) { g_calls++; return a.a + a.b; }
LL ll_add(LL a, LL b) { g_calls++; LL r = { a.a + b.a, a.b + b.b }; return r; }
long long ll_sum(LL a) { g_calls++; return a.a + a.b; }
I4 i4_make(int32_t a, int32_t b, int32_t c, int32_t d) { g_calls++; I4 r = { a, b, c, d }; return r; }
int32_t i4_sum(I4 v) { g_calls++; return v.a + v.b + v.c + v.d; }
BI bi_make(bool flag, int32_t v) { g_calls++; BI r = { flag, v }; return r; }
int32_t bi_get(BI b) { g_calls++; return (b.flag ? 1000 : 0) + b.v; }

double id_in_mutate(const ID *p) { g_calls++; double old = p->x + p->y; ((ID *)p)->x = 999; ((ID *)p)->y = -1.0; return old; }
int32_t fill_id(ID *p) { g_calls++; p->x = 7; p->y = 2.5; return 0; }
int32_t fill_dd(DD *p) { g_calls++; p->a = 1.25; p->b = -3.5; return 9; }
int32_t fill_i4(I4 *p) { g_calls++; p->a = 1; p->b = 2; p->c = 3; p->d = 4; return 0; }
int32_t read_before_write(ID *p) { g_calls++; int32_t saw = p->x; p->x = 5; p->y = 6.0; return saw; }

int32_t sum_i32(const int32_t *xs, int32_t n) { g_calls++; int32_t s = 0; for (int i = 0; i < n; i++) s += xs[i]; return s; }
int64_t sum_i64(const int64_t *xs, int32_t n) { g_calls++; int64_t s = 0; for (int i = 0; i < n; i++) s += xs[i]; return s; }
double sum_f64(const double *xs, int32_t n) { g_calls++; double s = 0; for (int i = 0; i < n; i++) s += xs[i]; return s; }
float bump_f32(float *xs, int32_t n) { g_calls++; float s = 0; for (int i = 0; i < n; i++) { xs[i] += 1.0f; s += xs[i]; } return s; }
int32_t null_i32(const int32_t *xs, int32_t n) { g_calls++; (void)n; return xs != NULL; }

int32_t apply_bin(int32_t x, int32_t y, int32_t (*f)(int32_t, int32_t)) {
    g_cb_calls++;
    int32_t r = f(x, y);
    g_after++;
    return r;
}
double apply_f64(double x, double (*f)(double)) { g_cb_calls++; double r = f(x); g_after++; return r; }
float apply_f32(float x, float (*f)(float)) { g_cb_calls++; float r = f(x); g_after++; return r; }
int32_t apply_bool(int32_t x, int32_t (*f)(int32_t, int32_t)) { g_cb_calls++; return f(x, !x); }
void apply_void(int32_t x, void (*f)(int32_t)) { g_cb_calls++; f(x); g_after++; }
int32_t apply_two(int32_t x, int32_t (*f)(int32_t), int32_t (*g)(int32_t)) {
    g_cb_calls++;
    return f(x) * 100 + g(x + 1);
}
int64_t apply_i64(int64_t x, int64_t y, int64_t (*f)(int64_t, int64_t)) {
    g_cb_calls++;
    return f(x, y);
}
"""

# Struct/callback declarations used by the main script.
DECLS = (
    '  struct II: [ x: int32, y: int32 ]\n'
    '  struct ID: [ x: int32, y: float64 ]\n'
    '  struct DI: [ y: float64, x: int32 ]\n'
    '  struct FF: [ a: float32, b: float32 ]\n'
    '  struct DD: [ a: float64, b: float64 ]\n'
    '  struct LL: [ a: int64, b: int64 ]\n'
    '  struct I4: [ a: int32, b: int32, c: int32, d: int32 ]\n'
    '  struct BI: [ flag: bool, v: int32 ]\n'
    '  callback Bin: (int32, int32) -> int32\n'
    '  callback F64: (float64) -> float64\n'
    '  callback F32: (float32) -> float32\n'
    '  callback I64: (int64, int64) -> int64\n'
    '  callback One: (int32) -> int32\n'
    '  callback Vd: (int32) -> none\n'
)


def decl_block(qlib, body):
    return 'foreign ' + qlib + ': [\n' + body + ']\n'


def main():
    tmp = tempfile.mkdtemp(prefix="bx_ffi_g3bc_")
    lib = os.path.join(tmp, "libg3bc.so")
    csrc = os.path.join(tmp, "g3bc.c")
    write(csrc, FIXTURE_C)
    cc = subprocess.run(["gcc", "-shared", "-fPIC", "-O2", "-o", lib, csrc],
                        capture_output=True, text=True)
    if cc.returncode != 0:
        print("  SKIP  fixture library build failed: " + cc.stderr.strip())
        return 1
    qlib = '"' + lib + '"'

    # ── 1. compile-time rejections ──────────────────────────────────────────
    compile_cases = [
        ("struct bad field type",
         '  struct S: [ a: str ]\n  func f() -> none\n',
         "field 'a' has invalid type 'str'"),
        ("struct zero fields",
         '  struct S: [ ]\n  func f() -> none\n',
         "must have 1..8 fields"),
        ("struct duplicate field",
         '  struct S: [ a: int32, a: int32 ]\n  func f() -> none\n',
         "duplicate struct field 'a'"),
        ("callback bad arg type",
         '  callback C: (str) -> int32\n  func f() -> none\n',
         "callback 'C': parameter 1 has invalid type 'str'"),
        ("callback bad ret",
         '  callback C: (int32) -> str\n  func f() -> none\n',
         "callback 'C': invalid return type 'str'"),
        ("callback too many args",
         '  callback C: (int32, int32, int32, int32, int32, int32, int32) -> int32\n  func f() -> none\n',
         "callback 'C': at most 6 parameters"),
        ("callback with mode",
         '  callback C: (int32) -> int32\n  func f(g: out C) -> none\n',
         "a callback parameter cannot have a mode qualifier"),
        ("return callback",
         '  callback C: (int32) -> int32\n  func f() -> C\n',
         "returning a callback is not supported"),
        ("unknown struct param",
         '  func f(p: Nope) -> none\n',
         "invalid parameter type"),
        ("in on callback",
         '  callback C: (int32) -> int32\n  func f(p: in C) -> none\n',
         "a callback parameter cannot have a mode qualifier"),
        ("consumes on struct",
         '  struct S: [ a: int32 ]\n  func f(p: S consumes) -> none\n',
         "'consumes' is only valid on a 'handle' parameter"),
        ("duplicate type",
         '  struct S: [ a: int32 ]\n  struct S: [ b: int32 ]\n  func f() -> none\n',
         "duplicate type declaration 'S'"),
    ]
    for label, body, needle in compile_cases:
        p = run_script(tmp, "bad.bx", decl_block(qlib, body) + 'write(1)\n')
        check(p.returncode != 0 and needle in (p.stdout + p.stderr),
              "compile reject: " + label, p.stdout + p.stderr)

    # ── 2. bind-time shape checks (catchable at run) ────────────────────────
    bind_cases = [
        ("by-value struct > 16 bytes",
         '  struct D3: [ a: float64, b: float64, c: float64 ]\n'
         '  func g3x_noop(p: D3) -> int32\n',
         "struct 'D3' is 24 bytes; by-value structs are limited to 16 bytes"),
        ("return struct > 16 bytes",
         '  struct D3: [ a: float64, b: float64, c: float64 ]\n'
         '  func g3x_noop() -> D3\n',
         "struct 'D3' is 24 bytes; by-value struct returns are limited to 16 bytes"),
        ("register budget",
         '  struct DD: [ a: float64, b: float64 ]\n'
         '  func g3x_noop(a: DD, b: DD, c: DD, d: DD, e: DD, f: DD) -> int32\n',
         "more argument registers than the x86-64 ABI provides"),
    ]
    for label, extra, needle in bind_cases:
        body = extra + '  func g3x_noop(a: int32) -> int32\n' \
               if "func g3x_noop" not in extra else extra
        # Shape checks run before dlopen/dlsym by design, so the missing
        # symbols are never reached.
        p = run_script(tmp, "bind.bx", decl_block(qlib, body) + 'write(1)\n')
        check(p.returncode != 0 and needle in (p.stdout + p.stderr),
              "bind reject: " + label, p.stdout + p.stderr)
        # The bind error path frees the declaration table before raising;
        # the message must be formatted from copies (ASan used to report a
        # heap-use-after-free here when it read st->name / st->size).
        if ASAN_BIN and os.path.exists(ASAN_BIN):
            sp = os.path.join(tmp, "bind_asan.bx")
            write(sp, decl_block(qlib, body) + 'write(1)\n')
            env_a = base_env({"ASAN_OPTIONS": "detect_leaks=1:abort_on_error=1",
                              "UBSAN_OPTIONS": "print_stacktrace=1:halt_on_error=1"})
            pr = subprocess.run([ASAN_BIN, "bind_asan.bx"], cwd=tmp, env=env_a,
                                capture_output=True, text=True, timeout=60)
            bad = ("ERROR: AddressSanitizer" in pr.stderr or
                   "LeakSanitizer" in pr.stderr or
                   "runtime error:" in pr.stderr)
            check(pr.returncode != 0 and needle in (pr.stdout + pr.stderr) and not bad,
                  "bind reject (ASan): " + label, pr.stdout + pr.stderr)

    # ── 3. struct ABI oracle (all layouts, args and returns) ────────────────
    decl = decl_block(qlib, DECLS + (
        '  func reset() -> none\n'
        '  func g_calls_fn() -> int32\n'
        '  func g_cb_calls_fn() -> int32\n'
        '  func g_after_fn() -> int32\n'
        '  func ii_make(x: int32, y: int32) -> II\n'
        '  func ii_sum(p: II) -> int32\n'
        '  func ii_add(a: II, b: II) -> II\n'
        '  func ii_check_layout() -> int32\n'
        '  func id_make(x: int32, y: float64) -> ID\n'
        '  func id_mix(p: ID) -> float64\n'
        '  func id_add(a: ID, b: ID) -> ID\n'
        '  func id_check_layout() -> int32\n'
        '  func di_make(x: int32, y: float64) -> DI\n'
        '  func di_mix(p: DI) -> float64\n'
        '  func ff_add(a: FF, b: FF) -> FF\n'
        '  func ff_sum(a: FF) -> float32\n'
        '  func dd_add(a: DD, b: DD) -> DD\n'
        '  func dd_sum(a: DD) -> float64\n'
        '  func ll_add(a: LL, b: LL) -> LL\n'
        '  func ll_sum(a: LL) -> int64\n'
        '  func i4_make(a: int32, b: int32, c: int32, d: int32) -> I4\n'
        '  func i4_sum(v: I4) -> int32\n'
        '  func bi_make(flag: bool, v: int32) -> BI\n'
        '  func bi_get(b: BI) -> int32\n'
        '  func id_in_mutate(p: in ID) -> float64\n'
        '  func fill_id(p: out ID) -> int32\n'
        '  func fill_dd(p: out DD) -> int32\n'
        '  func fill_i4(p: out I4) -> int32\n'
        '  func read_before_write(p: out ID) -> int32\n'
        '  func sum_i32(xs: in int32, n: int32) -> int32\n'
        '  func sum_i64(xs: in int64, n: int32) -> int64\n'
        '  func sum_f64(xs: in float64, n: int32) -> float64\n'
        '  func bump_f32(xs: in float32, n: int32) -> float32\n'
        '  func null_i32(xs: in int32, n: int32) -> int32\n'
        '  func apply_bin(x: int32, y: int32, f: Bin) -> int32\n'
        '  func apply_f64(x: float64, f: F64) -> float64\n'
        '  func apply_f32(x: float32, f: F32) -> float32\n'
        '  func apply_bool(x: int32, f: Bin) -> int32\n'
        '  func apply_void(x: int32, f: Vd) -> none\n'
        '  func apply_two(x: int32, f: One, g: One) -> int32\n'
        '  func apply_i64(x: int64, y: int64, f: I64) -> int64\n'
    ))
    script = decl + (
        'letx a: ii_make(3, 4)\n'
        'write("ii=", a["x"], ",", a["y"], " sum=", ii_sum(a), " add=", ii_add(a, ii_make(10, 20))["x"])\n'
        'write("iilayout=", ii_check_layout())\n'
        'letx p: id_make(3, 4.5)\n'
        'write("id=", p["x"], ",", p["y"], " mix=", id_mix(p))\n'
        'letx q: id_add(p, id_make(1, 0.5))\n'
        'write("idadd=", q["x"], ",", q["y"])\n'
        'write("idlayout=", id_check_layout())\n'
        'letx d: di_make(2, 8.75)\n'
        'write("di=", d["y"], ",", d["x"], " mix=", di_mix(d))\n'
        'letx f1: #{"a": 1.5, "b": 2.25}\n'
        'letx f2: #{"a": 0.5, "b": 0.75}\n'
        'letx fs: ff_add(f1, f2)\n'
        'write("ff=", fs["a"], ",", fs["b"], " sum=", ff_sum(f1))\n'
        'letx dd: dd_add(#{"a": 1.0, "b": 2.0}, #{"a": 3.5, "b": 4.5})\n'
        'write("dd=", dd["a"], ",", dd["b"], " sum=", dd_sum(dd))\n'
        'letx ll: ll_add(#{"a": 10000000000, "b": 2}, #{"a": 3, "b": 4})\n'
        'write("ll=", ll["a"], ",", ll["b"], " sum=", ll_sum(ll))\n'
        'letx i4: i4_make(1, 2, 3, 4)\n'
        'write("i4=", i4["a"], ",", i4["b"], ",", i4["c"], ",", i4["d"], " sum=", i4_sum(i4))\n'
        'letx bi: bi_make(true, 5)\n'
        'write("bi=", bi["flag"], ",", bi["v"], " get=", bi_get(bi), " false=", bi_get(bi_make(false, 7)))\n'
        'write("inmut=", id_in_mutate(p), " p=", p["x"], ",", p["y"])\n'
        'letx o: #{"x": 0, "y": 0.0}\n'
        'write("fill=", fill_id(&o), " o=", o["x"], ",", o["y"])\n'
        'letx od: #{"a": 0.0, "b": 0.0}\n'
        'write("filldd=", fill_dd(&od), " od=", od["a"], ",", od["b"])\n'
        'letx oi: #{"a": 0, "b": 0, "c": 0, "d": 0}\n'
        'fill_i4(&oi)\n'
        'write("filli4=", oi["a"], ",", oi["b"], ",", oi["c"], ",", oi["d"])\n'
        'letx saw: #{"x": 99, "y": 1.0}\n'
        'write("saw=", read_before_write(&saw), " o=", saw["x"], ",", saw["y"])\n'
        'letx xs: /[1, 2, 3, 4]\n'
        'write("sumi32=", sum_i32(xs, 4), " xs0=", xs[0])\n'
        'write("sumi64=", sum_i64(/[10000000000, 20], 2))\n'
        'write("sumf64=", sum_f64(/[1.0, 2.0, 3.5], 3))\n'
        'letx f32s: /[1.0, 2.0]\n'
        'write("bumpf32=", bump_f32(f32s, 2), " f0=", f32s[0])\n'
        'write("empty=", null_i32(/[], 0), ",", sum_i32(/[], 0))\n'
        'func add(a, b) -> int32: [ <~ a + b ]\n'
        'func twice(x) -> float64: [ <~ x * 2.0 ]\n'
        'func hf(x) -> float32: [ <~ x + 0.5 ]\n'
        'func muli64(a, b) -> int64: [ <~ a * b ]\n'
        'write("cb=", apply_bin(10, 20, add))\n'
        'write("cbf64=", apply_f64(2.5, twice))\n'
        'write("cbf32=", apply_f32(1.25, hf))\n'
        'write("cbi64=", apply_i64(1000000, 1000000, muli64))\n'
        'write("cbbool=", apply_bool(0, add))\n'
        'letx seen: 0\n'
        'func take(x) -> none: [ seen = x + 1 ]\n'
        'apply_void(41, take)\n'
        'write("void=", seen)\n'
        'func inc(x) -> int32: [ <~ x + 1 ]\n'
        'func dec(x) -> int32: [ <~ x - 1 ]\n'
        'write("two=", apply_two(5, inc, dec))\n'
        'write("counts=", g_calls_fn(), ",", g_cb_calls_fn(), ",", g_after_fn())\n'
        'write("done")\n'
    )
    p = run_script(tmp, "main.bx", script)
    want = "\n".join([
        "ii= 3 , 4  sum= 7  add= 13",
        "iilayout= 804",
        "id= 3 , 4.5  mix= 9.0",
        "idadd= 4 , 5.0",
        "idlayout= 1608",
        "di= 8.75 , 2  mix= 15.125",
        "ff= 2.0 , 3.0  sum= 3.75",
        "dd= 4.5 , 6.5  sum= 11.0",
        "ll= 10000000003 , 6  sum= 10000000009",
        "i4= 1 , 2 , 3 , 4  sum= 10",
        "bi= true , 5  get= 1005  false= 7",
        "inmut= 7.5  p= 3 , 4.5",
        "fill= 0  o= 7 , 2.5",
        "filldd= 9  od= 1.25 , -3.5",
        "filli4= 1 , 2 , 3 , 4",
        "saw= 0  o= 5 , 6.0",
        "sumi32= 10  xs0= 1",
        "sumi64= 10000000020",
        "sumf64= 6.5",
        "bumpf32= 5.0  f0= 1.0",
        "empty= 1 , 0",
        "cb= 30",
        "cbf64= 5.0",
        "cbf32= 1.75",
        "cbi64= 1000000000000",
        "cbbool= 1",
        "void= 42",
        "two= 605",
        "counts= 33 , 7 , 4",
        "done",
    ]) + "\n"
    check(p.returncode == 0 and p.stdout == want,
          "struct ABI oracle, in/out/list copy semantics, callbacks",
          repr(p.stdout) + p.stderr)

    # ── 4. pre-call fault corpus: C must never be entered ───────────────────
    faults = [
        ("struct arg not a map", 'write(ii_sum(5))\n',
         "expects struct II, got int"),
        ("struct missing field", 'write(ii_sum(#{"x": 1}))\n',
         "struct II is missing field 'y'"),
        ("struct extra field", 'write(ii_sum(#{"x": 1, "y": 2, "z": 3}))\n',
         "struct II has unexpected field 'z'"),
        ("struct wrong field type", 'write(id_mix(#{"x": 1, "y": 2}))\n',
         "field 'y' expects float64, got int"),
        ("struct int32 range", 'write(ii_sum(#{"x": 3000000000, "y": 2}))\n',
         "field 'x' value 3000000000 is out of range for int32"),
        ("out struct wrong var type", 'letx m: 1\nfill_id(&m)\n',
         "expects struct ID, got int"),
        ("out struct missing &", 'letx m: #{"x": 0, "y": 0.0}\nfill_id(m)\n',
         "is an out parameter and expects '&variable'"),
        ("in list element wrong type", 'sum_i32(/[1, 2.0], 2)\n',
         "element 1 expects int32, got float"),
        ("in list element range", 'sum_i32(/[3000000000], 1)\n',
         "element 0 value 3000000000 is out of range for int32"),
        ("in list not a list", 'sum_i32("abc", 1)\n',
         "expects list, got str"),
        ("callback not a function", 'apply_bin(1, 2, 5)\n',
         "expects callback Bin, got int"),
        ("callback foreign function", 'func f(x) -> int32: [ <~ 1 ]\napply_bin(1, 2, ii_make)\n',
         "expects callback Bin, got foreign function"),
        ("callback wrong arity", 'func f(x) -> int32: [ <~ x ]\napply_bin(1, 2, f)\n',
         "callback Bin expects a function with 2 parameter(s)"),
    ]
    for label, body, needle in faults:
        p = run_script(tmp, "fault.bx", decl + 'reset()\ntry: [\n' + body +
                       '] catch e: [\n  write("err=", e)\n]\nwrite("calls=", g_calls_fn())\n')
        ok = (p.returncode == 0 and ("err=" in p.stdout) and needle in p.stdout
              and p.stdout.rstrip().endswith("calls= 0"))
        check(ok, "pre-call fault: " + label + " (C not entered)",
              p.stdout + p.stderr)

    # ── 5. callback errors: caught, C completes, then re-raised ─────────────
    cb_err = decl + (
        'reset()\n'
        'func boom(a, b) -> int32: [ letx z: 1 / (a - a) <~ z ]\n'
        'try: [\n  letx r: apply_bin(4, 5, boom)\n  write("NOT CAUGHT")\n] catch e: [\n  write("e1=", e)\n]\n'
        'write("after1=", g_after_fn(), ",cb=", g_cb_calls_fn())\n'
        'func wrong(a, b) -> int32: [ <~ "no" ]\n'
        'try: [ apply_bin(1, 2, wrong) ] catch e: [ write("e2=", e) ]\n'
        'func big(a, b) -> int32: [ <~ 3000000000 ]\n'
        'try: [ apply_bin(1, 2, big) ] catch e: [ write("e3=", e) ]\n'
        'func badf(x) -> float64: [ <~ "x" ]\n'
        'try: [ apply_f64(1.0, badf) ] catch e: [ write("e4=", e) ]\n'
        'letx seen: 0\n'
        'func badv(x) -> none: [ letx z: 1 / (x - x) ]\n'
        'try: [ apply_void(1, badv) ] catch e: [ write("e5=", e) ]\n'
        'write("after2=", g_after_fn(), ",cb=", g_cb_calls_fn())\n'
        'write("ok=", apply_bin(2, 3, add0))\n'
    )
    # define add0 before use
    cb_err = cb_err.replace('write("ok=", apply_bin(2, 3, add0))',
                            'func add0(a, b) -> int32: [ <~ a + b ]\nwrite("ok=", apply_bin(2, 3, add0))')
    p = run_script(tmp, "cberr.bx", cb_err)
    want_cb = "\n".join([
        "e1= division by zero",
        "after1= 1 ,cb= 1",
        "e2= callback 'wrong': return value expects int32, got str",
        "e3= callback 'big': return value 3000000000 is out of range for int32",
        "e4= callback 'badf': return value expects float64, got str",
        "e5= division by zero",
        "after2= 5 ,cb= 5",
        "ok= 5",
    ]) + "\n"
    check(p.returncode == 0 and p.stdout == want_cb,
          "callback errors propagate after C returns (no unwind through C)",
          repr(p.stdout) + p.stderr)

    # ── 5b. reentrant callback on the same slot ─────────────────────────────
    # Gate 3 audit item: the per-slot wrapper chunk caches its argument
    # constants in place.  A callback that calls the same foreign function
    # recursively with itself re-enters the same slot while the outer wrapper
    # call is live; both the success and error paths must stay intact.
    reent = decl + (
        'func rec(a, b) -> int32: [\n'
        '  if a <= 0: [ <~ b ]\n'
        '  <~ apply_bin(a - 1, b + 1, rec) + 1\n'
        ']\n'
        'write("reent=", apply_bin(5, 10, rec))\n'
        'func fail(a, b) -> int32: [\n'
        '  if a <= 0: [ letx z: 1 / (a - a) <~ z ]\n'
        '  <~ apply_bin(a - 1, b + 1, fail) + 1\n'
        ']\n'
        'try: [ apply_bin(3, 0, fail) ] catch e: [ write("err=", e) ]\n'
        'write("after")\n'
    )
    p = run_script(tmp, "cbreent.bx", reent)
    want_reent = "reent= 20\nerr= division by zero\nafter\n"
    check(p.returncode == 0 and p.stdout == want_reent,
          "reentrant callback on the same slot (nested dispatch + error)",
          repr(p.stdout) + p.stderr)
    if ASAN_BIN and os.path.exists(ASAN_BIN):
        write(os.path.join(tmp, "cbreent.bx"), reent)
        env_a = base_env({"ASAN_OPTIONS": "detect_leaks=1:abort_on_error=1",
                          "UBSAN_OPTIONS": "print_stacktrace=1:halt_on_error=1"})
        pr = subprocess.run([ASAN_BIN, "cbreent.bx"], cwd=tmp, env=env_a,
                            capture_output=True, text=True, timeout=60)
        bad = ("ERROR: AddressSanitizer" in pr.stderr or
               "LeakSanitizer" in pr.stderr or
               "runtime error:" in pr.stderr)
        check(pr.returncode == 0 and pr.stdout == want_reent and not bad,
              "reentrant callback (ASan/UBSan): same slot, nested dispatch + error",
              pr.stdout + pr.stderr)

    # ── 6. engine parity + .bxc cold/warm ───────────────────────────────────
    cache_tmp = os.path.join(tmp, "cache")
    os.makedirs(cache_tmp, exist_ok=True)
    env_c = {"BLOOMX_CACHE_DIR": cache_tmp}
    p_cold = run_script(tmp, "cache.bx", script, extra_env=env_c)
    p_warm = run_script(tmp, "cache.bx", script, extra_env=env_c)
    p_vm = run_script(tmp, "cache.bx", script, extra_env={"BLOOMX_JIT_FASTPATH": "0"})
    check(p_cold.returncode == 0 and p_cold.stdout == want and p_warm.returncode == 0
          and p_warm.stdout == want and p_vm.returncode == 0 and p_vm.stdout == want,
          ".bxc cold/warm and VM-only output parity",
          repr((p_cold.stdout, p_warm.stdout, p_vm.stdout)))

    # ── 7. ASan/UBSan leak-checked lane ─────────────────────────────────────
    if ASAN_BIN and os.path.exists(ASAN_BIN):
        loop_script = decl + (
            'letx p: id_make(2, 3.5)\n'
            'letx i: 0\n'
            'cycle while i <| 100: [\n'
            '  letx q: id_add(p, id_make(i, 0.25))\n'
            '  letx m: #{"x": 0, "y": 0.0}\n'
            '  fill_id(&m)\n'
            '  letx s: inmut_probe(p)\n'
            '  letx o: id_in_mutate(p)\n'
            '  i = i + 1\n'
            ']\n'
        )
        loop_script = loop_script.replace('  letx s: inmut_probe(p)\n', '')
        loop_script += (
            'letx sum: 0\n'
            'letx xs: /[1, 2, 3]\n'
            'cycle while i <| 150: [ sum = sum + sum_i32(xs, 3) i = i + 1 ]\n'
            'func add(a, b) -> int32: [ <~ a + b ]\n'
            'cycle while i <| 200: [ sum = sum + apply_bin(i, 2, add) i = i + 1 ]\n'
            'write("ok=", sum)\n'
        )
        path = os.path.join(tmp, "asan.bx")
        write(path, loop_script)
        env = base_env({"ASAN_OPTIONS": "detect_leaks=1:abort_on_error=1",
                        "UBSAN_OPTIONS": "print_stacktrace=1:halt_on_error=1"})
        pr = subprocess.run([ASAN_BIN, "asan.bx"], cwd=tmp, env=env,
                            capture_output=True, text=True, timeout=120)
        bad = ("ERROR: AddressSanitizer" in pr.stderr or
               "runtime error:" in pr.stderr or
               "LeakSanitizer" in pr.stderr)
        check(pr.returncode == 0 and pr.stdout.startswith("ok=") and not bad,
              "ASan/UBSan leak-checked lane (temps, struct buffers, callback slots)",
              pr.stdout + pr.stderr)

    print("\n  Results: %d passed, %d failed" % (passes, fails))
    return 0 if fails == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
