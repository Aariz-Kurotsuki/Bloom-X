#!/usr/bin/env python3
"""Deterministic FFI fuzzer for the BloomX foreign-call bridge.

Generates a random-but-seeded program over one C fixture library and checks
it against a Python model:
  * every valid call must return the C result (exact stdout);
  * every rejected call (wrong type, int32 overflow, out misuse, retired
    handle) must be a catchable BloomX error with the exact documented
    message and must NOT enter C (fixture call counter);
  * handles: create / tag / out-handle / destroy / consumes-after-failure /
    retired reuse;
  * no crashes, no sanitizer reports, no leaks on the ASan/UBSan lane;
  * a second Gate 3 lane (in-pointer lists, by-value/in/out structs,
    callbacks) checks valid results, pre-call rejection with C not entered,
    and callback runtime errors re-raised after C completes its frame.

Usage: ffi_fuzz.py BIN [VM_BIN [ASAN_BIN [SEED [COUNT]]]]
"""
import os
import random
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BIN = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else os.path.join(ROOT, "bloomx"))
VM_BIN = os.path.abspath(sys.argv[2]) if len(sys.argv) > 2 and sys.argv[2] != "-" else None
ASAN_BIN = os.path.abspath(sys.argv[3]) if len(sys.argv) > 3 and sys.argv[3] != "-" else None
SEED = int(sys.argv[4]) if len(sys.argv) > 4 else 20261223
COUNT = int(sys.argv[5]) if len(sys.argv) > 5 else 250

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


def write(path, text):
    with open(path, "w") as f:
        f.write(text)


FIXTURE_C = r"""
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static int g_calls = 0;
static int g_tags[64];
static int g_next = 0;

int fz_calls(void) { return g_calls; }
void fz_reset(void) { g_calls = 0; g_next = 0; }
int fz_i32(int32_t a) { g_calls++; return (int)a; }
int64_t fz_i64(int64_t a) { g_calls++; return a; }
int fz_f32_to_i32(float a) { g_calls++; return (int)(a * 2.0f); }
int fz_f64_to_i32(double a) { g_calls++; return (int)(a * 2.0); }
int fz_bool(int b) { g_calls++; return b ? 1 : 0; }
int fz_str_len(const char *s) { g_calls++; return s ? (int)strlen(s) : -1; }
const char *fz_str_ret(const char *s) {
    g_calls++;
    if (!s || !*s) return NULL;
    return "ok";
}
int fz_mix(int32_t a, int64_t b, double c, int d, const char *e) {
    g_calls++;
    return (int)((uint32_t)a & 0xffu) + (int)(b & 0xff) + (int)(c * 4.0) + d
           + (e ? (int)strlen(e) : 0);
}
int fz_out_i32(int32_t *out, int32_t v) { g_calls++; *out = v; return 0; }
int fz_out_i64(int64_t *out, int64_t v) { g_calls++; *out = v; return 7; }
int fz_out_f64(double *out, double v) { g_calls++; *out = v; return 0; }
int fz_out_bool(int *out, int v) { g_calls++; *out = v & 1; return 0; }
void *fz_new(int tag) {
    g_calls++;
    int i = g_next++ % 64;
    g_tags[i] = tag;
    return &g_tags[i];
}
int fz_tag(void *p) { g_calls++; return p ? *(int *)p : -1; }
int fz_destroy(void *p) { g_calls++; (void)p; return 0; }
int fz_destroy_fail(void *p) { g_calls++; (void)p; return -1; }
int fz_out_handle(void **out, int tag) {
    g_calls++;
    int i = g_next++ % 64;
    g_tags[i] = tag;
    *out = &g_tags[i];
    return 0;
}
"""

DECL = """foreign "{lib}": [
  func fz_calls() -> int32
  func fz_reset() -> none
  func fz_i32(a: int32) -> int32
  func fz_i64(a: int64) -> int64
  func fz_f32_to_i32(a: float32) -> int32
  func fz_f64_to_i32(a: float64) -> int32
  func fz_bool(b: bool) -> int32
  func fz_str_len(s: str) -> int32
  func fz_str_ret(s: str) -> str
  func fz_mix(a: int32, b: int64, c: float64, d: int32, e: str) -> int32
  func fz_out_i32(out: out int32, v: int32) -> int32
  func fz_out_i64(out: out int64, v: int64) -> int32
  func fz_out_f64(out: out float64, v: float64) -> int32
  func fz_out_bool(out: out bool, v: int32) -> int32
  func fz_new(tag: int32) -> handle
  func fz_tag(p: handle) -> int32
  func fz_destroy(p: handle consumes) -> int32
  func fz_destroy_fail(p: handle consumes) -> int32
  func fz_out_handle(out: out handle, tag: int32) -> int32
]
"""

def bxs(s):
    """BloomX string literal (double quotes only)."""
    out = ['"']
    for ch in s:
        if ch == '"':
            out.append('\\"')
        elif ch == '\\':
            out.append('\\\\')
        elif ch == '\n':
            out.append('\\n')
        elif ch == '\t':
            out.append('\\t')
        else:
            out.append(ch)
    out.append('"')
    return "".join(out)


I32_EDGES = [0, 1, -1, 7, -7, 123456, -123456, 2147483647, -2147483648]
I64_EDGES = [0, 1, -1, 1099511627776, -1099511627776, 9223372036854775807]
SHORT_STRS = ["", "a", "hello", "abcdef", "héllo", "a b c", "x" * 100]
I32_OOB = [2147483648, -2147483649, 4294967296, -4294967296]
F32_VALS = [-4.5, -1.25, 0.0, 1.5, 3.25, 7.5, 12.0]


def err_foreign(fname, n, want, got):
    return ("foreign '%s': argument %d ('arg%d') expects %s, got %s"
            % (fname, n, n, want, got))


def err_oob(fname, n, value):
    return ("foreign '%s': argument %d ('arg%d') value %s is out of range for int32"
            % (fname, n, n, value))


def err_out_not_ref(fname, n):
    return ("foreign '%s': argument %d ('arg%d') is an out parameter and expects '&variable'"
            % (fname, n, n))


def err_not_out(fname, n):
    return ("foreign '%s': argument %d ('arg%d') is not an out parameter"
            % (fname, n, n))


def err_retired(fname, n, destroyer):
    return ("foreign '%s': argument %d ('arg%d') handle is no longer valid (destroyed by '%s')"
            % (fname, n, n, destroyer))


def generate(rng, count):
    """Return (body_lines, expected_lines).  Each case is independent."""
    lines = []
    want = []
    c_calls = 0
    var_id = 0

    def nv(prefix="v"):
        nonlocal var_id
        var_id += 1
        return "%s%d" % (prefix, var_id)

    def emit_catch(call, expected_err):
        lines.append("try: [")
        lines.append("    " + call)
        lines.append("] catch e: [")
        lines.append("    write(\"E \" + e)")
        lines.append("]")
        want.append("E " + expected_err)

    def emit_ok(expr, expected_text):
        lines.append("write(\"OK \" + " + expr + ")")
        want.append("OK " + expected_text)

    for _ in range(count):
        op = rng.randrange(20)
        if op in (0, 1, 2):  # valid i32
            v = rng.choice(I32_EDGES) if rng.random() < 0.6 else rng.randint(-2000000000, 2000000000)
            emit_ok("str(fz_i32(%d))" % v, str(v))
            c_calls += 1
        elif op == 3:  # i32 overflow
            v = rng.choice(I32_OOB)
            emit_catch("fz_i32(%d)" % v, err_oob("fz_i32", 1, v))
        elif op == 4:  # i32 wrong type
            emit_catch("fz_i32(\"bad\")", err_foreign("fz_i32", 1, "int32", "str"))
        elif op == 5:  # valid i64
            v = rng.choice(I64_EDGES) if rng.random() < 0.6 else rng.randint(-10**12, 10**12)
            emit_ok("str(fz_i64(%d))" % v, str(v))
            c_calls += 1
        elif op == 6:  # floats
            v = rng.choice(F32_VALS)
            emit_ok("str(fz_f32_to_i32(%s))" % repr(v), str(int(v * 2.0)))
            c_calls += 1
            v = rng.choice(F32_VALS)
            emit_ok("str(fz_f64_to_i32(%s))" % repr(v), str(int(v * 2.0)))
            c_calls += 1
        elif op == 7:  # float wrong types
            emit_catch("fz_f32_to_i32(3)", err_foreign("fz_f32_to_i32", 1, "float32", "int"))
            emit_catch("fz_f64_to_i32(true)", err_foreign("fz_f64_to_i32", 1, "float64", "bool"))
        elif op == 8:  # bool
            b = rng.choice([True, False])
            emit_ok("str(fz_bool(%s))" % ("true" if b else "false"), "1" if b else "0")
            c_calls += 1
            emit_catch("fz_bool(1)", err_foreign("fz_bool", 1, "bool", "int"))
        elif op in (9, 10):  # str args, short and long
            s = rng.choice(SHORT_STRS) if rng.random() < 0.7 else "".join(
                rng.choice("abcdefghij") for _ in range(rng.randint(120, 400)))
            emit_ok("str(fz_str_len(%s))" % bxs(s), str(len(s.encode("utf-8"))))
            c_calls += 1
            r = "none" if s == "" else "ok"
            lines.append("letx r%s: fz_str_ret(%s)" % (var_id + 1, bxs(s)))
            var_id += 1
            lines.append("if r%d == none: [ write(\"R none\") ] else: [ write(\"R ok\") ]" % var_id)
            want.append("R " + r)
            c_calls += 1
            emit_catch("fz_str_len(5)", err_foreign("fz_str_len", 1, "str", "int"))
        elif op == 11:  # mixed signature
            a = rng.choice(I32_EDGES)
            b = rng.choice([0, 5, 1234567, -99])
            c = rng.choice(F32_VALS)
            d = rng.randint(-1000, 1000)
            e = rng.choice(["", "abc", "hello", "x" * 150])
            expected = ((a & 0xff) + (b & 0xff) + int(c * 4.0) + d + len(e))
            # C returns int, arithmetic in Python must match C truncation toward zero
            emit_ok("str(fz_mix(%d, %d, %s, %d, %s))" % (a, b, repr(c), d, bxs(e)),
                    str(expected))
            c_calls += 1
        elif op == 12:  # out i32
            v = rng.choice([0, 1, -1, 123456, -123456, 2147483647, -2147483648])
            lines.append("letx o%s: 0" % var_id)
            o = var_id
            var_id += 1
            lines.append("letx rr%s: fz_out_i32(&o%d, %d)" % (var_id, o, v))
            r = var_id
            var_id += 1
            lines.append("write(\"OK \" + str(rr%d) + \" \" + str(o%d))" % (r, o))
            want.append("OK 0 %d" % v)
            c_calls += 1
        elif op == 13:  # out i64 / f64 / bool
            k = rng.randrange(3)
            lines.append("letx o%s: %s" % (var_id, "0" if k == 0 else ("0.0" if k == 1 else "false")))
            o = var_id
            var_id += 1
            if k == 0:
                v = rng.choice([0, 1099511627776, -1099511627776])
                lines.append("letx rr%s: fz_out_i64(&o%d, %d)" % (var_id, o, v))
                lines.append("write(\"OK \" + str(rr%d) + \" \" + str(o%d))" % (var_id, o))
                want.append("OK 7 %d" % v)
            elif k == 1:
                v = rng.choice(F32_VALS)
                lines.append("fz_out_f64(&o%d, %s)" % (o, repr(v)))
                lines.append("write(\"OK \" + str(num.int(o%d * 4.0)))" % o)
                want.append("OK %d" % int(v * 4.0))
            else:
                v = rng.randrange(2)
                lines.append("letx rr%s: fz_out_bool(&o%d, %d)" % (var_id, o, v))
                lines.append("write(\"OK \" + str(rr%d) + \" \" + str(o%d))" % (var_id, o))
                want.append("OK 0 %s" % ("true" if v else "false"))
            var_id += 1
            c_calls += 1
        elif op == 14:  # out misuse: plain value / wrong variable type / & on non-out
            k = rng.randrange(3)
            if k == 0:
                emit_catch("fz_out_i32(5, 1)", err_out_not_ref("fz_out_i32", 1))
            elif k == 1:
                lines.append("letx os%s: \"not-int\"" % var_id)
                s = var_id
                var_id += 1
                emit_catch("fz_out_i32(&os%d, 1)" % s, err_foreign("fz_out_i32", 1, "int32", "str"))
            else:
                lines.append("letx q%s: 0" % var_id)
                q = var_id
                var_id += 1
                emit_catch("fz_i32(&q%d)" % q, err_not_out("fz_i32", 1))
        elif op in (15, 16):  # valid handle lifecycle
            tag = rng.randint(-1000, 1000)
            h = nv("h")
            lines.append("letx %s: fz_new(%d)" % (h, tag))
            c_calls += 1
            emit_ok("str(fz_tag(%s))" % h, str(tag))
            c_calls += 1
            lines.append("fz_destroy(%s)" % h)
            c_calls += 1
            emit_catch("fz_tag(%s)" % h, err_retired("fz_tag", 1, "fz_destroy"))
            emit_catch("fz_destroy(%s)" % h, err_retired("fz_destroy", 1, "fz_destroy"))
        elif op == 17:  # out handle
            tag = rng.randint(-1000, 1000)
            oh = nv("oh")
            lines.append("letx %s: none" % oh)
            lines.append("fz_out_handle(&%s, %d)" % (oh, tag))
            c_calls += 1
            emit_ok("str(fz_tag(%s))" % oh, str(tag))
            c_calls += 1
            lines.append("fz_destroy(%s)" % oh)
            c_calls += 1
        elif op == 18:  # consumes even when C returns an error code
            tag = rng.randint(-1000, 1000)
            h = nv("hf")
            lines.append("letx %s: fz_new(%d)" % (h, tag))
            c_calls += 1
            lines.append("letx df%s: fz_destroy_fail(%s)" % (var_id, h))
            var_id += 1
            lines.append("write(\"OK \" + str(df%d))" % (var_id - 1))
            want.append("OK -1")
            c_calls += 1
            emit_catch("fz_tag(%s)" % h, err_retired("fz_tag", 1, "fz_destroy_fail"))
        else:  # none/NULL handling and wrong handle type
            emit_ok("str(fz_tag(none))", "-1")
            c_calls += 1
            emit_catch("fz_tag(5)", err_foreign("fz_tag", 1, "handle", "int"))
            lines.append("fz_destroy(none)")
            c_calls += 1

    lines.append("write(\"CALLS \" + str(fz_calls()))")
    want.append("CALLS %d" % c_calls)
    return lines, want


# ── Gate 3a-2 / 3b / 3c fuzz lanes ─────────────────────────────────────────
# A second fixture exercises in-pointer lists, structs (by value, in, out) and
# callbacks with the same rules: every valid call matches the Python model,
# every rejected call is the exact documented catchable error raised before C
# is entered, and callback runtime errors are re-raised after C completes its
# frame (C counter still increments).
G3_FIXTURE_C = r"""
#include <stdint.h>

static int g3_call_count = 0;
int32_t g3_calls(void) { return g3_call_count; }
void g3_reset(void) { g3_call_count = 0; }

typedef struct { int32_t x; double y; } Point;
typedef struct { int64_t a; int64_t b; } Pair;

int32_t g3_sum(const int32_t *xs, int32_t n) {
    g3_call_count++;
    int32_t s = 0;
    for (int i = 0; i < n; i++) s += xs[i];
    return s;
}
int64_t g3_sum64(const int64_t *xs, int32_t n) {
    g3_call_count++;
    int64_t s = 0;
    for (int i = 0; i < n; i++) s += xs[i];
    return s;
}
float g3_sumf(const float *xs, int32_t n) {
    g3_call_count++;
    float s = 0.0f;
    for (int i = 0; i < n; i++) s += xs[i];
    return s;
}
double g3_sumd(const double *xs, int32_t n) {
    g3_call_count++;
    double s = 0.0;
    for (int i = 0; i < n; i++) s += xs[i];
    return s;
}
Point g3_add(Point a, Point b) {
    g3_call_count++;
    Point r = { a.x + b.x, a.y + b.y };
    return r;
}
Pair g3_pair(Pair a, Pair b) {
    g3_call_count++;
    Pair r = { a.a + b.a, a.b + b.b };
    return r;
}
double g3_norm(const Point *p) {
    g3_call_count++;
    return (double)p->x * (double)p->x + p->y * p->y;
}
int32_t g3_touch(Point *p) {
    g3_call_count++;
    int32_t old = p->x;
    p->x = 999;
    p->y = -1.0;
    return old;
}
int32_t g3_fill(Point *p) {
    g3_call_count++;
    p->x = 7;
    p->y = 2.5;
    return 42;
}
int32_t g3_apply(int32_t x, int32_t y, int32_t (*f)(int32_t, int32_t)) {
    g3_call_count++;
    return f(x, y);
}
double g3_apply_d(double x, double (*f)(double)) {
    g3_call_count++;
    return f(x);
}
"""

G3_DECL = """foreign "{lib}": [
  struct Point: [ x: int32, y: float64 ]
  struct Pair: [ a: int64, b: int64 ]
  callback Bin: (int32, int32) -> int32
  callback Un: (float64) -> float64
  func g3_calls() -> int32
  func g3_reset() -> none
  func g3_sum(xs: in int32, n: int32) -> int32
  func g3_sum64(xs: in int64, n: int32) -> int64
  func g3_sumf(xs: in float32, n: int32) -> float32
  func g3_sumd(xs: in float64, n: int32) -> float64
  func g3_add(a: Point, b: Point) -> Point
  func g3_pair(a: Pair, b: Pair) -> Pair
  func g3_norm(p: in Point) -> float64
  func g3_touch(p: in Point) -> int32
  func g3_fill(p: out Point) -> int32
  func g3_apply(x: int32, y: int32, f: Bin) -> int32
  func g3_apply_d(x: float64, f: Un) -> float64
]
func fz_cb_add(a, b) -> int32: [ <~ a + b ]
func fz_cb_mul(a, b) -> int32: [ <~ a * b ]
func fz_cb_once(x) -> float64: [ <~ x * 1.5 ]
func fz_cb_arity(a) -> int32: [ <~ a ]
func fz_cb_boom(a, b) -> int32: [ letx z: 1 / (a - a) <~ z ]
func fz_cb_wrong(a, b) -> int32: [ <~ "no" ]
func fz_cb_big(a, b) -> int32: [ <~ a + b ]
func fz_cb_badf(x) -> float64: [ <~ "x" ]
"""


def g3_mk_list(items):
    return "/[" + ", ".join(items) + "]"


def g3_write_ray(name, x, y):
    """BloomX map literal for Point with an exact float y."""
    return '#{"x": %d, "y": %s}' % (x, repr(float(y)))


def generate_g3(rng, count):
    lines = []
    want = []
    c_calls = 0
    vid = 0

    def nv(prefix="v"):
        nonlocal vid
        vid += 1
        return "%s%d" % (prefix, vid)

    def emit_ok(expr, expected_text):
        lines.append('write("OK " + ' + expr + ")")
        want.append("OK " + expected_text)

    def emit_err(call, expected_err):
        lines.append("try: [")
        lines.append("    " + call)
        lines.append('] catch e: [')
        lines.append('    write("E " + e)')
        lines.append("]")
        want.append("E " + expected_err)

    HALVES = [-2.5, -1.0, 0.0, 1.5, 3.5, 4.5, 5.5]
    for _ in range(count):
        op = rng.randrange(24)
        if op in (0, 1, 2):  # in-list int32 valid, incl. empty
            n = 0 if rng.random() < 0.12 else rng.randint(1, 6)
            # Keep sums inside int32 so the Python model and C agree.
            vals = [rng.choice([0, 1, -1, 7, -9, 12345, -12345]) if rng.random() < 0.5
                    else rng.randint(-100000, 100000) for _ in range(n)]
            lst = g3_mk_list([str(v) for v in vals])
            emit_ok("str(g3_sum(%s, %d))" % (lst, n),
                    str(sum(vals)))
            c_calls += 1
        elif op == 3:  # in-list int64 valid
            n = rng.randint(1, 4)
            vals = [rng.choice([0, 1, -1, 1099511627776, -1099511627776,
                                9223372036854775807, -9223372036854775808])
                    for _ in range(n)]
            # avoid sum overflow in model -> use small + one big
            vals = [rng.randint(-1000, 1000) for _ in range(n)]
            lst = g3_mk_list([str(v) for v in vals])
            emit_ok("str(g3_sum64(%s, %d))" % (lst, n), str(sum(vals)))
            c_calls += 1
        elif op == 4:  # in-list float32/float64 valid
            n = rng.randint(1, 5)
            vals = [rng.choice(HALVES) for _ in range(n)]
            lst = g3_mk_list([repr(v) for v in vals])
            if rng.randrange(2) == 0:
                emit_ok("str(num.int(g3_sumf(%s, %d) * 2.0))" % (lst, n),
                        str(int(sum(vals) * 2.0)))
            else:
                emit_ok("str(num.int(g3_sumd(%s, %d) * 2.0))" % (lst, n),
                        str(int(sum(vals) * 2.0)))
            c_calls += 1
        elif op == 5:  # in-list rejected before C
            k = rng.randrange(4)
            if k == 0:
                emit_err("g3_sum(5, 1)",
                         "foreign 'g3_sum': argument 1 ('arg1') expects list, got int")
            elif k == 1:
                emit_err('g3_sum(/[1, 2.5], 2)',
                         "foreign 'g3_sum': argument 1 ('arg1') element 1 expects int32, got float")
            elif k == 2:
                emit_err("g3_sum(/[1, 3000000000], 2)",
                         "foreign 'g3_sum': argument 1 ('arg1') element 1 value 3000000000 is out of range for int32")
            else:
                emit_err('g3_sum64(/[1, "x"], 2)',
                         "foreign 'g3_sum64': argument 1 ('arg1') element 1 expects int64, got str")
        elif op in (6, 7, 8):  # struct by value (Point and Pair)
            x1 = rng.randint(-1000, 1000); y1 = rng.choice(HALVES)
            x2 = rng.randint(-1000, 1000); y2 = rng.choice(HALVES)
            v = nv("r")
            lines.append("letx %s: g3_add(%s, %s)" % (
                v, g3_write_ray("a", x1, y1), g3_write_ray("b", x2, y2)))
            emit_ok('str(%s["x"]) + " " + str(num.int(%s["y"] * 2.0))' % (v, v),
                    "%d %d" % (x1 + x2, int((y1 + y2) * 2.0)))
            c_calls += 1
            if op == 8:
                a1 = rng.randint(-10**9, 10**9); a2 = rng.randint(-10**9, 10**9)
                p = nv("q")
                lines.append('letx %s: g3_pair(#{"a": %d, "b": %d}, #{"a": %d, "b": %d})' % (
                    p, a1, a2, -a2, -a1))
                emit_ok('str(%s["a"]) + " " + str(%s["b"])' % (p, p),
                        "%d %d" % (a1 - a2, a2 - a1))
                c_calls += 1
        elif op == 9:  # struct by-value rejected before C
            k = rng.randrange(4)
            if k == 0:
                emit_err('g3_add(#{"x": 1}, #{"x": 2, "y": 0.5})',
                         "foreign 'g3_add': argument 1 ('arg1') struct Point is missing field 'y'")
            elif k == 1:
                emit_err('g3_add(#{"x": 1, "y": 0.5, "z": 9}, #{"x": 2, "y": 0.5})',
                         "foreign 'g3_add': argument 1 ('arg1') struct Point has unexpected field 'z'")
            elif k == 2:
                emit_err('g3_add(#{"x": 1, "y": "bad"}, #{"x": 2, "y": 0.5})',
                         "foreign 'g3_add': argument 1 ('arg1') field 'y' expects float64, got str")
            else:
                emit_err('g3_add(#{"x": 3000000000, "y": 0.5}, #{"x": 2, "y": 0.5})',
                         "foreign 'g3_add': argument 1 ('arg1') field 'x' value 3000000000 is out of range for int32")
        elif op in (10, 11):  # in struct copy semantics
            x = rng.randint(-100, 100); y = rng.choice(HALVES)
            p = nv("p")
            lines.append("letx %s: %s" % (p, g3_write_ray("p", x, y)))
            if op == 10:
                emit_ok("str(num.int(g3_norm(%s) * 4.0))" % p,
                        str(int((x * x + y * y) * 4.0)))
            else:
                emit_ok('str(g3_touch(' + p + ')) + " " + str(' + p + '["x"]) + " " + str(num.int(' + p + '["y"] * 2.0))',
                        "%d %d %d" % (x, x, int(y * 2.0)))
            c_calls += 1
        elif op == 12:  # in-struct rejected before C
            emit_err('g3_norm(#{"y": 2.5})',
                     "foreign 'g3_norm': argument 1 ('arg1') struct Point is missing field 'x'")
            emit_err('g3_norm(3)',
                     "foreign 'g3_norm': argument 1 ('arg1') expects struct Point, got int")
        elif op in (13, 14):  # out struct valid
            o = nv("o")
            lines.append("letx %s: #{\"x\": 0, \"y\": 0.0}" % o)
            lines.append("letx fr%s: g3_fill(&%s)" % (vid + 1, o))
            vid += 1
            emit_ok('str(fr%d) + " " + str(%s["x"]) + " " + str(num.int(%s["y"] * 2.0))' % (vid, o, o),
                    "42 7 5")
            c_calls += 1
        elif op == 15:  # out struct rejected before C
            k = rng.randrange(2)
            if k == 0:
                emit_err("g3_fill(5)",
                         "foreign 'g3_fill': argument 1 ('arg1') is an out parameter and expects '&variable'")
            else:
                lines.append('letx ov%s: 3' % vid)
                o = vid
                vid += 1
                emit_err("g3_fill(&ov%d)" % o,
                         "foreign 'g3_fill': argument 1 ('arg1') expects struct Point, got int")
        elif op in (16, 17):  # callbacks valid (Bin, Un)
            a = rng.randint(-1000, 1000); b = rng.randint(-1000, 1000)
            fn = rng.choice(["fz_cb_add", "fz_cb_mul"])
            val = (a + b) if fn == "fz_cb_add" else (a * b)
            emit_ok("str(g3_apply(%d, %d, %s))" % (a, b, fn), str(val))
            c_calls += 1
            if op == 17:
                x = rng.choice(HALVES)
                emit_ok("str(num.int(g3_apply_d(%s, fz_cb_once) * 2.0))" % repr(x),
                        str(int(x * 1.5 * 2.0)))
                c_calls += 1
        elif op == 18:  # callback rejected before C
            k = rng.randrange(3)
            if k == 0:
                emit_err("g3_apply(1, 2, 5)",
                         "foreign 'g3_apply': argument 3 ('arg3') expects callback Bin, got int")
            elif k == 1:
                emit_err("g3_apply(1, 2, g3_calls)",
                         "foreign 'g3_apply': argument 3 ('arg3') expects callback Bin, got foreign function")
            else:
                emit_err("g3_apply(1, 2, fz_cb_arity)",
                         "foreign 'g3_apply': argument 3 ('arg3') callback Bin expects a function with 2 parameter(s)")
        elif op in (19, 20):  # callback runtime errors: C completes, then re-raised
            k = rng.randrange(4) if op == 19 else 2
            # `op == 20` is always the int32 range case
            if k == 0:
                emit_err("g3_apply(4, 5, fz_cb_boom)", "division by zero")
            elif k == 1:
                emit_err("g3_apply(1, 2, fz_cb_wrong)",
                         "callback 'fz_cb_wrong': return value expects int32, got str")
            elif k == 2:
                emit_err("g3_apply(2000000000, 2000000000, fz_cb_big)",
                         "callback 'fz_cb_big': return value 4000000000 is out of range for int32")
            else:
                emit_err("g3_apply_d(1.5, fz_cb_badf)",
                         "callback 'fz_cb_badf': return value expects float64, got str")
            c_calls += 1
            # C frame must have finished: the next read shows the call counted.
        elif op == 21:  # callback error followed by a valid call still works
            emit_err("g3_apply(1, 1, fz_cb_boom)", "division by zero")
            c_calls += 1
            emit_ok("str(g3_apply(10, 20, fz_cb_add))", "30")
            c_calls += 1
        elif op == 22:  # callback error mixed with out struct (no stale error)
            o = nv("o")
            lines.append('letx %s: #{"x": 0, "y": 0.0}' % o)
            emit_err("g3_apply(2, 2, fz_cb_boom)", "division by zero")
            c_calls += 1
            lines.append("g3_fill(&%s)" % o)
            emit_ok('str(%s["x"])' % o, "7")
            c_calls += 1
        else:  # valid calls of every shape together
            vals = [1, 2, 3]
            emit_ok("str(g3_sum(%s, 3))" % g3_mk_list([str(v) for v in vals]),
                    str(sum(vals)))
            c_calls += 1
            emit_ok("str(g3_apply(3, 4, fz_cb_add))", "7")
            c_calls += 1

    lines.append('write("CALLS " + str(g3_calls()))')
    want.append("CALLS %d" % c_calls)
    return lines, want


def run_g3_lane(name, binpath, libpath, seed, count, tmp, extra_env=None):
    rng = random.Random(seed ^ 0x3BC)
    body, want = generate_g3(rng, count)
    script = (G3_DECL.format(lib=libpath) + "g3_reset()\n" +
              "\n".join(body) + "\n")
    path = os.path.join(tmp, "g3fuzz_%s.bx" % name)
    write(path, script)
    env = dict(os.environ)
    for k in ("BLOOMX_CACHE_DIR", "BLOOMX_NO_CACHE", "BLOOMX_CACHE_DEBUG",
              "BLOOMX_HISTORY_FILE", "BLOOMX_JIT_LOOP_STATS",
              "BLOOMX_JIT_FUNC_STATS", "BLOOMX_SJIT", "BLOOMX_SJIT_STATS",
              "ASAN_OPTIONS", "UBSAN_OPTIONS", "LD_PRELOAD"):
        env.pop(k, None)
    env["NO_COLOR"] = "1"
    if extra_env:
        env.update(extra_env)
    p = subprocess.run([binpath, path], cwd=tmp, env=env,
                       capture_output=True, text=True, timeout=180)
    return p, "\n".join(want) + "\n"


def build_g3_lib(tmp, name, cflags):
    lib = os.path.join(tmp, name)
    csrc = os.path.join(tmp, "g3_fixture.c")
    if not os.path.exists(csrc):
        write(csrc, G3_FIXTURE_C)
    cc = subprocess.run(["gcc", "-shared", "-fPIC", "-O2"] + cflags +
                        ["-o", lib, csrc],
                        capture_output=True, text=True)
    if cc.returncode != 0:
        raise RuntimeError(cc.stderr)
    return lib


def run_lane(name, binpath, libpath, seed, count, tmp, extra_env=None):
    rng = random.Random(seed)
    body, want = generate(rng, count)
    script = DECL.format(lib=libpath) + "fz_reset()\n" + "\n".join(body) + "\n"
    path = os.path.join(tmp, "fuzz_%s.bx" % name)
    write(path, script)
    env = dict(os.environ)
    for k in ("BLOOMX_CACHE_DIR", "BLOOMX_NO_CACHE", "BLOOMX_CACHE_DEBUG",
              "BLOOMX_HISTORY_FILE", "BLOOMX_JIT_LOOP_STATS",
              "BLOOMX_JIT_FUNC_STATS", "BLOOMX_SJIT", "BLOOMX_SJIT_STATS",
              "ASAN_OPTIONS", "UBSAN_OPTIONS", "LD_PRELOAD"):
        env.pop(k, None)
    env["NO_COLOR"] = "1"
    if extra_env:
        env.update(extra_env)
    p = subprocess.run([binpath, path], cwd=tmp, env=env,
                       capture_output=True, text=True, timeout=180)
    return p, "\n".join(want) + "\n"


def build_lib(tmp, name, cflags):
    lib = os.path.join(tmp, name)
    csrc = os.path.join(tmp, "fz_fixture.c")
    if not os.path.exists(csrc):
        write(csrc, FIXTURE_C)
    cc = subprocess.run(["gcc", "-shared", "-fPIC", "-O2"] + cflags +
                        ["-o", lib, csrc],
                        capture_output=True, text=True)
    if cc.returncode != 0:
        raise RuntimeError(cc.stderr)
    return lib


def main():
    tmp = tempfile.mkdtemp(prefix="bx_ffi_fuzz_")
    try:
        lib = build_lib(tmp, "libfzfuzz.so", [])
    except RuntimeError as e:
        print("  SKIP  fixture build failed: " + str(e).strip())
        return 1

    p, want = run_lane("default", BIN, lib, SEED, COUNT, tmp)
    ok = p.returncode == 0 and p.stdout == want and p.stderr == ""
    detail = ""
    if not ok:
        got = p.stdout.splitlines()
        exp = want.splitlines()
        for i in range(max(len(got), len(exp))):
            g = got[i] if i < len(got) else "<missing>"
            e = exp[i] if i < len(exp) else "<missing>"
            if g != e:
                detail = "line %d: got %r want %r; stderr=%r" % (i + 1, g, e, p.stderr[:300])
                break
        if not detail:
            detail = "rc=%d stderr=%r" % (p.returncode, p.stderr[:300])
    check(ok, "default binary: %d random cases match model (seed %d)" % (COUNT, SEED), detail)

    if VM_BIN:
        pv, wantv = run_lane("vm", VM_BIN, lib, SEED, COUNT, tmp)
        check(pv.returncode == 0 and pv.stdout == want and pv.stderr == "",
              "VM-only binary matches model byte-for-byte",
              repr(pv.stdout[:100]) + " " + repr(pv.stderr[:200]))

    if ASAN_BIN:
        try:
            alib = build_lib(tmp, "libfzfuzz_asan.so",
                             ["-fsanitize=address,undefined"])
        except RuntimeError as e:
            check(False, "ASan fixture build", str(e))
            alib = None
        if alib:
            pa, wanta = run_lane(
                "asan", ASAN_BIN, alib, SEED, COUNT, tmp,
                extra_env={"ASAN_OPTIONS": "detect_leaks=1:abort_on_error=1",
                           "UBSAN_OPTIONS": "print_stacktrace=1:halt_on_error=1"})
            leaked = ("AddressSanitizer" in pa.stderr or
                      "LeakSanitizer" in pa.stderr or
                      "runtime error:" in pa.stderr)
            check(pa.returncode == 0 and pa.stdout == want and pa.stderr == ""
                  and not leaked,
                  "ASan/UBSan binary + fixture: identical output, zero errors, zero leaks",
                  repr(pa.stdout[:100]) + " stderr=" + repr(pa.stderr[:400]))

    # ── Gate 3a-2 / 3b / 3c lanes ─────────────────────────────────────────
    try:
        g3lib = build_g3_lib(tmp, "libg3fuzz.so", [])
    except RuntimeError as e:
        print("  SKIP  Gate 3 fixture build failed: " + str(e).strip())
        return 1
    g3count = max(40, COUNT // 4)
    p3, want3 = run_g3_lane("default", BIN, g3lib, SEED, g3count, tmp)
    detail3 = ""
    ok3 = p3.returncode == 0 and p3.stdout == want3 and p3.stderr == ""
    if not ok3:
        got = p3.stdout.splitlines(); exp = want3.splitlines()
        for i in range(max(len(got), len(exp))):
            g = got[i] if i < len(got) else "<missing>"
            e = exp[i] if i < len(exp) else "<missing>"
            if g != e:
                detail3 = "line %d: got %r want %r; stderr=%r" % (
                    i + 1, g, e, p3.stderr[:300])
                break
        if not detail3:
            detail3 = "rc=%d stderr=%r" % (p3.returncode, p3.stderr[:300])
    check(ok3, "Gate 3 lane (in-lists/structs/callbacks): %d cases match model" % g3count,
          detail3)

    if VM_BIN:
        pv3, _ = run_g3_lane("vm", VM_BIN, g3lib, SEED, g3count, tmp)
        check(pv3.returncode == 0 and pv3.stdout == want3 and pv3.stderr == "",
              "Gate 3 lane on VM-only binary matches model byte-for-byte",
              repr(pv3.stdout[:100]) + " " + repr(pv3.stderr[:200]))

    if ASAN_BIN:
        try:
            a3lib = build_g3_lib(tmp, "libg3fuzz_asan.so",
                                 ["-fsanitize=address,undefined"])
        except RuntimeError as e:
            check(False, "Gate 3 ASan fixture build", str(e))
            a3lib = None
        if a3lib:
            pa3, _ = run_g3_lane(
                "asan", ASAN_BIN, a3lib, SEED, g3count, tmp,
                extra_env={"ASAN_OPTIONS": "detect_leaks=1:abort_on_error=1",
                           "UBSAN_OPTIONS": "print_stacktrace=1:halt_on_error=1"})
            leaked3 = ("AddressSanitizer" in pa3.stderr or
                       "LeakSanitizer" in pa3.stderr or
                       "runtime error:" in pa3.stderr)
            check(pa3.returncode == 0 and pa3.stdout == want3 and
                  pa3.stderr == "" and not leaked3,
                  "Gate 3 lane ASan/UBSan: identical output, zero errors, zero leaks",
                  repr(pa3.stdout[:100]) + " stderr=" + repr(pa3.stderr[:400]))

    print()
    print("  Results: %d passed, %d failed" % (passes, fails))
    return 0 if fails == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
