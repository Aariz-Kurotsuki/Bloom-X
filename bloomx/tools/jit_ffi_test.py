#!/usr/bin/env python3
"""Native JIT FFI tests.

Compiles a small C helper library (two shared objects) and checks that the
native JIT calls foreign functions directly through the SysV x86-64 ABI from
loops and function bodies, with results and errors identical to the bytecode
VM:

  * every FFI scalar type (int32, int64, float32, float64, bool) as argument
    and return value, including 6 register arguments, mixed int/float
    arguments with more than two xmm registers, int32 sign extension and
    float32 narrowing/widening precision;
  * int32 range errors (argument 1): exact VM message, uncaught and caught,
    in a top-level loop, a function loop and a natively compiled function
    body, for positive and negative out-of-range values; boundary values
    INT32_MIN / INT32_MAX stay valid;
  * wrong argument type, wrong arity and `str` arguments fall back to the
    VM and report the exact VM errors (or work, for `str`);
  * try/catch around loops and calls;
  * reassigning a foreign binding invalidates cached native loop/function
    code (falls back to the VM and calls the new function); reassigning the
    same function keeps the native code;
  * a build with -DBLOOMX_JIT_FLOAT=0 declines float foreign calls (VM
    fallback, identical results) while integer foreign loops stay native;
  * P3 string concat in native function bodies (`a + b` where both are str
    parameters/locals/literals): result, UTF-8 length, comparison,
    truthiness, reassignment, loop accumulation, discarded expression and
    error paths (none operand, mixed str + int, nested/call operands that
    stay on the VM) match the bytecode-only build exactly.

Usage: jit_ffi_test.py ./bloomx [/path/to/bloomx-no-float] [/path/to/bloomx-vm-only]
The second and third binaries are optional (the `make test-jit-ffi` target
builds both).
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile

BIN = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else "./bloomx")
NOFLOAT_BIN = None
if len(sys.argv) > 2 and sys.argv[2]:
    NOFLOAT_BIN = os.path.abspath(sys.argv[2])
elif os.environ.get("BLOOMX_NOFLOAT_BIN"):
    NOFLOAT_BIN = os.path.abspath(os.environ["BLOOMX_NOFLOAT_BIN"])
# Optional bytecode-only reference binary (-DBLOOMX_JIT_FASTPATH=0): when
# given, every P3 string-concat script is also run on it and the outputs
# (stdout, stderr, exit code) must match the JIT binary exactly.
VM_BIN = None
if len(sys.argv) > 3 and sys.argv[3]:
    VM_BIN = os.path.abspath(sys.argv[3])
elif os.environ.get("BLOOMX_VMONLY_BIN"):
    VM_BIN = os.path.abspath(os.environ["BLOOMX_VMONLY_BIN"])

passes = 0
fails = 0
TMP = None
DEFAULT_CACHE = None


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
    if DEFAULT_CACHE:
        env["BLOOMX_CACHE_DIR"] = DEFAULT_CACHE
    if extra:
        env.update(extra)
    return env


def run_script(binary, name, env=None, timeout=30):
    path = os.path.join(TMP, name)
    p = subprocess.run([binary, path], cwd=TMP, env=base_env(env),
                       capture_output=True, text=True, timeout=timeout)
    return p.returncode, p.stdout, p.stderr, p.stdout + p.stderr


def write(name, text):
    with open(os.path.join(TMP, name), "w") as f:
        f.write(text)


def parse_stats(out, kind):
    """Parse a loop-jit / func-jit stats line into a dict (or None)."""
    m = re.search(r"^" + kind + r": entries=(\d+) native=(\d+) errors=(\d+) "
                  r"fallback=(\d+) compiled=(\d+)", out, re.M)
    if not m:
        return None
    keys = ("entries", "native", "errors", "fallback", "compiled")
    return dict(zip(keys, (int(x) for x in m.groups())))


HELPER_C = r"""
#include <errno.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

int32_t add_i32(int32_t a, int32_t b) { return a + b; }
int64_t add_i64(int64_t a, int64_t b) { return a + b; }
int64_t mul_i64(int64_t a, int64_t b) { return a * b; }
int64_t sum6_i64(int64_t a, int64_t b, int64_t c, int64_t d, int64_t e,
                 int64_t f) { return a + b + c + d + e + f; }
float   add_f32(float a, float b) { return a + b; }
double  add_f64(double a, double b) { return a + b; }
/* three doubles/float32 in xmm and three integers in rdi/rsi/rdx */
double  mix6(int32_t a, double b, int64_t c, float d, int32_t e, double f) {
    return (double)a + b + (double)c + (double)d + (double)e + f;
}
bool    is_even(int64_t x) { return (x & 1) == 0; }
int32_t count_true(bool a, bool b, bool c) {
    return (a ? 1 : 0) + (b ? 1 : 0) + (c ? 1 : 0);
}
int32_t echo_i32(int32_t x) { return x; }
float   echo_f32(float x) { return x; }
double  echo_f64(double x) { return x; }
int64_t slen(const char *s) { return (int64_t)strlen(s); }

/* Gate 2: str/none returns, ffi.errno, edge numbers. */
const char *cname(void) { return "jit"; }
static int64_t g_bump = 0;
void bump(int64_t n) { g_bump += n; }
int64_t bump_get(void) { return g_bump; }
int64_t set_errno(int64_t code) { errno = (int)code; return 0; }
int64_t echo_i64(int64_t x) { return x; }
/* Gate 4: str return variants (static, offset into input copy, NULL=none). */
const char *pick_str(int64_t which) {
    if (which == 0) return "alpha";
    if (which == 1) return "beta";
    return NULL;
}
const char *str_tail(const char *s, int64_t off) { return s + off; }
int64_t bits64(double x) { int64_t b; memcpy(&b, &x, 8); return b; }
double from_bits64(int64_t b) { double x; memcpy(&x, &b, 8); return x; }
int64_t is_nan64(double x) { return x != x; }
int64_t is_inf64(double x) { return isinf(x) ? (x > 0 ? 1 : -1) : 0; }
int64_t bits32(float x) { int32_t b; memcpy(&b, &x, 4); return (int64_t)b; }
float from_bits32(int64_t b) { int32_t r = (int32_t)b; float x; memcpy(&x, &r, 4); return x; }
"""

ALT_C = r"""
#include <stdint.h>

/* Same BloomX-visible name as the primary helper, different behaviour:
   lets a script rebind a foreign name to prove cached native code is
   invalidated. */
int32_t echo_i32(int32_t x) { return x * 2; }
int32_t dbl_i32(int32_t x) { return x * 2; }
"""

foreign_decl = None  # set in main once the helper library is built


def decl(body):
    return 'foreign "' + foreign_decl + '": [\n' + body + '\n]\n'


# Exact VM messages (must match the interpreter byte for byte).
RANGE_MSG = ("foreign 'echo_i32': argument 1 ('arg1') value 3000000000 "
             "is out of range for int32")
RANGE_NEG_MSG = ("foreign 'echo_i32': argument 1 ('arg1') value -3000000000 "
                 "is out of range for int32")
W32_MSG = "foreign 'echo_i32': argument 1 ('arg1') expects int32, got float"
W64_MSG = "foreign 'echo_f64': argument 1 ('arg1') expects float64, got int"
WF32_MSG = "foreign 'echo_f32': argument 1 ('arg1') expects float32, got int"
ARITY_MSG = "wrong number of arguments"


def main():
    global TMP, DEFAULT_CACHE, foreign_decl
    TMP = tempfile.mkdtemp(prefix="bx_jitffi_")
    DEFAULT_CACHE = os.path.join(TMP, "default_cache")
    os.makedirs(DEFAULT_CACHE, exist_ok=True)

    try:
        lib = os.path.join(TMP, "libbxjitffi.so")
        alt = os.path.join(TMP, "libbxjitffi_alt.so")
        csrc = os.path.join(TMP, "bxjitffi.c")
        asrc = os.path.join(TMP, "bxjitffi_alt.c")
        write("bxjitffi.c", HELPER_C)
        write("bxjitffi_alt.c", ALT_C)
        for src, out in ((csrc, lib), (asrc, alt)):
            cc = subprocess.run(["gcc", "-shared", "-fPIC", "-O2", "-o", out,
                                 src, "-lm"], capture_output=True, text=True)
            if cc.returncode != 0:
                print("  SKIP  helper library build failed: " +
                      cc.stderr.strip())
                return 1
        foreign_decl = lib
        qalt = '"' + alt + '"'

        # ── 1. Every FFI type through native loops and function bodies ──────
        write("t_typed.bx", decl(
            "    func add_i32(a: int32, b: int32) -> int32\n"
            "    func add_i64(a: int64, b: int64) -> int64\n"
            "    func mul_i64(a: int64, b: int64) -> int64\n"
            "    func sum6_i64(a: int64, b: int64, c: int64, d: int64, e: int64, f: int64) -> int64\n"
            "    func add_f32(a: float32, b: float32) -> float32\n"
            "    func add_f64(a: float64, b: float64) -> float64\n"
            "    func mix6(a: int32, b: float64, c: int64, d: float32, e: int32, f: float64) -> float64\n"
            "    func is_even(x: int64) -> bool\n"
            "    func count_true(a: bool, b: bool, c: bool) -> int32\n"
            "    func echo_i32(x: int32) -> int32\n"
            "    func echo_f32(x: float32) -> float32\n"
            "    func echo_f64(x: float64) -> float64\n") +
            """
func f_echo() -> int: [
    letx acc: 0
    letx i: 0
    cycle while i <| 1000: [
        acc = acc + echo_i32(i)
        i = i + 1
    ]
    <~ acc
]

func f_neg() -> int: [
    letx acc: 0
    letx i: 0
    cycle while i <| 1000: [
        acc = acc + echo_i32(-5)
        i = i + 1
    ]
    <~ acc
]

func f_add() -> int: [ <~ add_i32(20, 22) ]
func f_add64() -> int: [ <~ add_i64(20, 22) ]

func f_f64() -> float: [
    letx acc: 0.0
    letx i: 0
    cycle while i <| 1000: [
        acc = acc + add_f64(1.5, 2.25)
        i = i + 1
    ]
    <~ acc
]

func f_f32() -> float: [
    letx acc: 0.0
    letx i: 0
    cycle while i <| 1000: [
        acc = acc + add_f32(1.5, 2.25)
        i = i + 1
    ]
    <~ acc
]

func f_f32ret() -> float: [
    letx acc: 0.0
    letx i: 0
    cycle while i <| 1000: [
        acc = acc + echo_f32(2.5)
        i = i + 1
    ]
    <~ acc
]

func f_mix() -> float: [
    letx acc: 0.0
    letx i: 0
    cycle while i <| 100: [
        acc = acc + mix6(1, 2.5, 3, 4.5, 5, 6.25)
        i = i + 1
    ]
    <~ acc
]

func f_bool() -> int: [
    letx c: 0
    letx i: 0
    cycle while i <| 1000: [
        if is_even(i): [ c = c + 1 ]
        i = i + 1
    ]
    <~ c
]

func f_boolarg() -> int: [
    letx acc: 0
    letx i: 0
    cycle while i <| 1000: [
        acc = acc + count_true(true, false, true)
        i = i + 1
    ]
    <~ acc
]

func f_i64() -> int: [
    letx acc: 0
    letx i: 0
    cycle while i <| 1000: [
        acc = acc + sum6_i64(1, 2, 3, 4, 5, i)
        i = i + 1
    ]
    <~ acc
]

func f_i64big() -> int: [
    letx acc: 0
    letx i: 0
    cycle while i <| 10: [
        acc = acc + mul_i64(1000000, 1000000)
        i = i + 1
    ]
    <~ acc
]

func f_prec() -> float: [
    letx r: 0.0
    letx i: 0
    cycle while i <| 2: [
        r = add_f32(0.1, 0.2)
        i = i + 1
    ]
    <~ r
]

func f_echo32prec() -> float: [
    letx r: 0.0
    letx i: 0
    cycle while i <| 1: [
        r = r + echo_f32(0.1)
        i = i + 1
    ]
    <~ r
]

write("f_echo", f_echo())
write("f_neg", f_neg())
write("f_add", f_add())
write("f_add64", f_add64())
write("f_f64", f_f64())
write("f_f32", f_f32())
write("f_f32ret", f_f32ret())
write("f_mix", f_mix())
write("f_bool", f_bool())
write("f_boolarg", f_boolarg())
write("f_i64", f_i64())
write("f_i64big", f_i64big())
write("f_prec", f_prec())
write("f_echo32prec", f_echo32prec())

letx top: 0
letx j: 0
cycle while j <| 1000: [
    top = top + echo_i32(j)
    j = j + 1
]
write("top", top)
""")
        rc, out, err, allout = run_script(
            BIN, "t_typed.bx",
            {"BLOOMX_JIT_LOOP_STATS": "1", "BLOOMX_JIT_FUNC_STATS": "1"})
        lines = out.splitlines()
        vals = {}
        for ln in lines:
            parts = ln.split(" ", 1)
            if len(parts) == 2:
                vals[parts[0]] = parts[1]
        ints = {"f_echo": "499500", "f_neg": "-5000", "f_add": "42",
                "f_add64": "42", "f_bool": "500", "f_boolarg": "2000",
                "f_i64": "514500", "f_i64big": "10000000000000",
                "top": "499500"}
        flts = {"f_f64": 3750.0, "f_f32": 3750.0, "f_f32ret": 2500.0,
                "f_mix": 2225.0}
        ok = rc == 0 and all(vals.get(k) == v for k, v in ints.items())
        for k, v in flts.items():
            try:
                ok = ok and abs(float(vals.get(k, "nan")) - v) < 1e-9
            except ValueError:
                ok = False
        check(ok, "typed FFI calls in native loops/functions (all types)",
              out + err)
        try:
            prec = float(vals.get("f_prec", "nan"))
            okp = abs(prec - 0.30000001192092896) < 1e-12
        except ValueError:
            okp = False
        check(okp, "float32 argument narrowing (0.1f + 0.2f)",
              vals.get("f_prec", ""))
        try:
            p32 = float(vals.get("f_echo32prec", "nan"))
            okp = abs(p32 - 0.10000000149011612) < 1e-12
        except ValueError:
            okp = False
        check(okp, "float32 return widening (echo_f32(0.1))",
              vals.get("f_echo32prec", ""))
        fs = parse_stats(allout, "func-jit")
        ls = parse_stats(allout, "loop-jit")
        check(fs is not None and fs["compiled"] >= 14 and
              fs["native"] == fs["compiled"] and fs["errors"] == 0 and
              fs["fallback"] == 0,
              "function bodies with FFI compile natively", str(fs))
        check(ls is not None and ls["compiled"] >= 1 and
              ls["native"] >= 1 and ls["errors"] == 0 and
              ls["fallback"] == 0,
              "top-level FFI loop compiles natively", str(ls))

        # ── 2. int32 range: uncaught and caught in a top-level loop ────────
        write("t_range_loop.bx", decl(
            "    func echo_i32(x: int32) -> int32\n") +
            "letx k: 0\n"
            "cycle while k <| 2: [\n"
            "    k = k + echo_i32(3000000000)\n"
            "]\n")
        rc, out, err, allout = run_script(
            BIN, "t_range_loop.bx", {"BLOOMX_JIT_LOOP_STATS": "1"})
        check(rc != 0 and RANGE_MSG in allout and not out.strip(),
              "loop int32 range error uncaught: exact VM message",
              allout[:300])
        ls = parse_stats(allout, "loop-jit")
        check(ls is not None and ls["compiled"] == 1 and ls["errors"] == 1 and
              ls["fallback"] == 0,
              "range error raised by native loop code", str(ls))

        write("t_range_loop_neg.bx", decl(
            "    func echo_i32(x: int32) -> int32\n") +
            "letx k: 0\n"
            "cycle while k <| 2: [\n"
            "    k = k + echo_i32(-3000000000)\n"
            "]\n")
        rc, out, err, allout = run_script(BIN, "t_range_loop_neg.bx")
        check(rc != 0 and RANGE_NEG_MSG in allout,
              "loop int32 range error (negative value)", allout[:300])

        write("t_range_caught.bx", decl(
            "    func echo_i32(x: int32) -> int32\n") +
            """letx k: 0
try: [
    cycle while k <| 5: [
        k = k + echo_i32(3000000000)
    ]
] catch e: [
    write("top-msg", e)
    write("top-len", str.len(e))
]
write("top-k", k)

func h() -> int: [
    letx q: 0
    try: [
        cycle while q <| 5: [
            q = q + echo_i32(3000000000)
        ]
    ] catch e3: [
        write("h-msg", e3)
        write("h-len", str.len(e3))
    ]
    <~ q
]
write("h", h())

func neg() -> int: [
    letx q: 0
    try: [
        cycle while q <| 5: [
            q = q + echo_i32(-3000000000)
        ]
    ] catch e4: [
        write("neg-msg", e4)
        write("neg-len", str.len(e4))
    ]
    <~ q
]
write("neg", neg())
""")
        rc, out, err, allout = run_script(BIN, "t_range_caught.bx")
        rlen = str(len(RANGE_MSG))
        nlen = str(len(RANGE_NEG_MSG))
        check(rc == 0 and
              ("top-msg " + RANGE_MSG) in out and
              ("top-len " + rlen) in out and "top-k 0" in out and
              ("h-msg " + RANGE_MSG) in out and
              ("h-len " + rlen) in out and
              ("neg-msg " + RANGE_NEG_MSG) in out and
              ("neg-len " + nlen) in out,
              "loop int32 range error caught in top-level and function try",
              out + err)

        # ── 3. natively compiled function body: direct FFI call errors ─────
        write("t_range_func.bx", decl(
            "    func echo_i32(x: int32) -> int32\n"
            "    func add_i32(a: int32, b: int32) -> int32\n") +
            "func ok() -> int: [ <~ add_i32(20, 22) ]\n"
            "func boom() -> int: [ <~ echo_i32(3000000000) ]\n"
            'write("ok", ok())\n'
            "write(boom())\n")
        rc, out, err, allout = run_script(
            BIN, "t_range_func.bx", {"BLOOMX_JIT_FUNC_STATS": "1"})
        check(rc != 0 and "ok 42" in out and RANGE_MSG in allout,
              "function-body int32 range error uncaught: exact VM message",
              allout[:300])
        fs = parse_stats(allout, "func-jit")
        check(fs is not None and fs["compiled"] == 2 and fs["native"] == 1 and
              fs["errors"] == 1 and fs["fallback"] == 0,
              "range error raised by native function body", str(fs))

        write("t_range_caught_func.bx", decl(
            "    func echo_i32(x: int32) -> int32\n") +
            """func g() -> int: [
    try: [
        letx y: echo_i32(3000000000)
        write("inner", y)
    ] catch e: [
        write("caught", e)
        write("len", str.len(e))
    ]
    <~ 0
]
g()
""")
        rc, out, err, allout = run_script(BIN, "t_range_caught_func.bx")
        check(rc == 0 and ("caught " + RANGE_MSG) in out and
              ("len " + str(len(RANGE_MSG))) in out,
              "function-body int32 range error caught: exact VM message",
              out + err)

        # ── 4. int32 boundary values stay valid and native ────────────────
        write("t_bounds.bx", decl(
            "    func echo_i32(x: int32) -> int32\n") +
            """letx k: 0
letx mx: 0
cycle while k <| 3: [
    mx = echo_i32(2147483647)
    k = k + 1
]
write("max", mx)
letx j: 0
letx mn: 0
cycle while j <| 3: [
    mn = echo_i32(-2147483648)
    j = j + 1
]
write("min", mn)
""")
        rc, out, err, allout = run_script(
            BIN, "t_bounds.bx", {"BLOOMX_JIT_LOOP_STATS": "1"})
        ls = parse_stats(allout, "loop-jit")
        check(rc == 0 and "max 2147483647" in out and
              "min -2147483648" in out and ls is not None and
              ls["compiled"] == 2 and ls["native"] == 2 and
              ls["errors"] == 0 and ls["fallback"] == 0,
              "int32 INT32_MIN/INT32_MAX accepted in native loops",
              out + err + str(ls))

        # ── 5. wrong type / arity / str: fall back to the VM ──────────────
        write("t_wrong_funcs.bx", decl(
            "    func add_i32(a: int32, b: int32) -> int32\n"
            "    func echo_i32(x: int32) -> int32\n"
            "    func echo_f64(x: float64) -> float64\n"
            "    func echo_f32(x: float32) -> float32\n"
            "    func slen(s: str) -> int64\n") +
            """func tryit(k) -> str: [
    letx r: ""
    try: [
        if k == 1: [ letx t: add_i32(1) ]
        if k == 2: [ letx t: echo_i32(1.5) ]
        if k == 3: [ letx t: echo_f64(3) ]
        if k == 4: [ letx t: echo_f32(1) ]
    ] catch e: [ r = e ]
    <~ r
]
write("arity", tryit(1))
write("w32", tryit(2))
write("w64", tryit(3))
write("wf32", tryit(4))

func lstr() -> int: [
    letx acc: 0
    letx i: 0
    cycle while i <| 10: [
        acc = acc + slen("bloomx")
        i = i + 1
    ]
    <~ acc
]
write("lstr", lstr())
""")
        rc, out, err, allout = run_script(
            BIN, "t_wrong_funcs.bx", {"BLOOMX_JIT_FUNC_STATS": "1"})
        fs = parse_stats(allout, "func-jit")
        check(rc == 0 and
              ("arity " + ARITY_MSG) in out and
              ("w32 " + W32_MSG) in out and
              ("w64 " + W64_MSG) in out and
              ("wf32 " + WF32_MSG) in out and
              "lstr 60" in out,
              "wrong type/arity/str FFI calls fall back with exact VM errors",
              out + err)
        check(fs is not None and fs["compiled"] == 1 and
              fs["native"] >= 1 and fs["fallback"] >= 1,
              "wrong-type functions decline and str function goes native (Gate 4)",
              str(fs))

        write("t_wrong_loop.bx", decl(
            "    func echo_f64(x: float64) -> float64\n") +
            """letx k: 0
letx r: ""
try: [
    cycle while k <| 3: [
        letx t: echo_f64(3)
        k = k + 1
    ]
] catch e: [ r = e ]
write("wrong", r)
""")
        rc, out, err, allout = run_script(
            BIN, "t_wrong_loop.bx", {"BLOOMX_JIT_LOOP_STATS": "1"})
        ls = parse_stats(allout, "loop-jit")
        check(rc == 0 and ("wrong " + W64_MSG) in out and
              ls is not None and ls["compiled"] == 0 and
              ls["fallback"] == 1 and ls["errors"] == 0,
              "wrong-type loop declines and VM reports exact message",
              out + err + str(ls))

        # ── 5b. Gate 2/4: edge numbers native; str args/returns, none
        #        returns and ffi.errno loop sites native with VM-identical
        #        output ───────────────────────────────────────────────────
        write("t_gate2_edges.bx", decl(
            "    func echo_i64(x: int64) -> int64\n"
            "    func echo_i32(x: int32) -> int32\n"
            "    func echo_f32(x: float32) -> float32\n"
            "    func from_bits64(b: int64) -> float64\n"
            "    func is_nan64(x: float64) -> int64\n"
            "    func is_inf64(x: float64) -> int64\n"
            "    func from_bits32(b: int64) -> float32\n"
            "    func bits32(x: float32) -> int64\n") +
            """letx acc: 0
letx i: 0
cycle while i <| 4: [
    acc = acc + (echo_i64(9223372036854775807) - 9223372036854775806)
    acc = acc + (echo_i64(0 - 9223372036854775807 - 1) + 9223372036854775807)
    acc = acc + (echo_i32(-2147483648) + 2147483648)
    acc = acc + (echo_i32(2147483647) - 2147483647)
    acc = acc + is_nan64(from_bits64(9221120237041090560))
    acc = acc + is_inf64(from_bits64(9218868437227405312))
    acc = acc + is_inf64(from_bits64(-4503599627370496))
    acc = acc + bits32(echo_f32(from_bits32(2139095040)))
    acc = acc + bits32(echo_f32(from_bits32(-8388608)))
    i = i + 1
]
write("acc", acc)
""")
        rc, out, err, allout = run_script(
            BIN, "t_gate2_edges.bx", {"BLOOMX_JIT_LOOP_STATS": "1"})
        ls = parse_stats(allout, "loop-jit")
        rcv, outv, errv, _ = run_script(
            BIN, "t_gate2_edges.bx", {"BLOOMX_JIT": "0"})
        check(rc == 0 and "acc 8522825732" in out and
              ls is not None and ls["compiled"] == 1 and
              ls["native"] == 1 and ls["fallback"] == 0 and
              ls["errors"] == 0 and outv == out,
              "int64/int32/NaN/Inf/float32 edge bits stay native",
              out + err + str(ls) + outv + errv)

        write("t_gate2_fallback.bx", decl(
            "    func cname() -> str\n"
            "    func bump(n: int64) -> none\n"
            "    func bump_get() -> int64\n"
            "    func set_errno(code: int64) -> int64\n") +
            """letx a: 0
letx i: 0
cycle while i <| 5: [
    letx s: cname()
    a = a + len(s)
    i = i + 1
]
write("strloop", a)
letx j: 0
cycle while j <| 5: [
    bump(2)
    j = j + 1
]
write("noneloop", bump_get())
letx k: 0
letx e: 0
cycle while k <| 3: [
    set_errno(22)
    e = e + ffi.errno()
    k = k + 1
]
write("errloop", e)
letx m: 0
letx v: 0
letx w: 0
cycle while m <| 3: [
    set_errno(22)
    v = v + ffi.errno()
    bump_get()
    w = w + ffi.errno()
    m = m + 1
]
write("errclear", v)
write("errclear2", w)
""")
        rc, out, err, allout = run_script(
            BIN, "t_gate2_fallback.bx", {"BLOOMX_JIT_LOOP_STATS": "1"})
        ls = parse_stats(allout, "loop-jit")
        rcv, outv, errv, _ = run_script(
            BIN, "t_gate2_fallback.bx", {"BLOOMX_JIT": "0"})
        check(rc == 0 and rcv == 0 and
              out == ("strloop 15\nnoneloop 10\nerrloop 66\n"
                      "errclear 66\nerrclear2 0\n") and
              outv == out and ls is not None and
              ls["compiled"] == 4 and ls["fallback"] == 0 and
              ls["native"] == 4 and ls["errors"] == 0,
              "str args/returns, none returns and ffi.errno loops native, VM output matches",
              out + err + str(ls) + outv + errv)

        # ── 5c. Gate 4: str args/returns, none, comparisons and len in
        #        loops: native, VM-identical, with ownership cleanup ──────
        write("t_gate4_loop.bx", decl(
            "    func slen(s: str) -> int64\n"
            "    func pick_str(which: int64) -> str\n"
            "    func str_tail(s: str, off: int64) -> str\n") +
            """letx hits: 0
letx lens: 0
letx i: 0
cycle while i <| 6: [
    letx a: pick_str(0)
    letx b: pick_str(1)
    if a == "alpha": [ hits = hits + 1 ]
    if a != b: [ hits = hits + 10 ]
    if a == b: [ hits = hits + 100 ]
    if b == "beta": [ hits = hits + 1000 ]
    lens = lens + len(a)
    b = pick_str(0)
    if b == a: [ hits = hits + 1 ]
    i = i + 1
]
write("hits", hits)
write("lens", lens)
letx t: 0
letx j: 0
cycle while j <| 3: [
    if pick_str(0) == "alpha": [ t = t + 1 ]
    if pick_str(2) == none: [ t = t + 10 ]
    if none == pick_str(2): [ t = t + 100 ]
    if pick_str(2) != none: [ t = t + 1000 ]
    if pick_str(0) != "alpha": [ t = t + 10000 ]
    t = t + len(pick_str(0))
    pick_str(1)
    j = j + 1
]
write("owned", t)
letx outer: "bloomx"
letx n: 0
letx k: 0
cycle while k <| 4: [
    n = n + len(outer)
    if outer == "bloomx": [ n = n + 1 ]
    n = n + slen(outer)
    k = k + 1
]
write("outer", n)
letx nn: 0
letx m: 0
cycle while m <| 4: [
    letx q: pick_str(2)
    if q == none: [ nn = nn + 1 ]
    if none == q: [ nn = nn + 10 ]
    if q != "x": [ nn = nn + 100 ]
    if q == "x": [ nn = nn + 1000 ]
    m = m + 1
]
write("nonecmp", nn)
letx tl: 0
letx p: 0
cycle while p <| 3: [
    letx tail: str_tail("bloomx", 2)
    tl = tl + len(tail)
    if tail == "oomx": [ tl = tl + 1 ]
    tl = tl + slen(tail)
    p = p + 1
]
write("tail", tl)
""")
        rc, out, err, allout = run_script(
            BIN, "t_gate4_loop.bx", {"BLOOMX_JIT_LOOP_STATS": "1"})
        ls = parse_stats(allout, "loop-jit")
        check(rc == 0 and out == ("hits 6072\nlens 30\nowned 348\n"
                                  "outer 52\nnonecmp 444\ntail 27\n") and
              ls is not None and ls["compiled"] == 5 and
              ls["native"] == 5 and ls["fallback"] == 0 and
              ls["errors"] == 0,
              "Gate 4 str args/returns, none, ==/!= and len stay native",
              out + err + str(ls))

        # none-returning call bound to a loop-local letx (zero-slot) and
        # the call as a discarded expression statement.
        write("t_gate4_nonelet.bx", decl(
            "    func bump(n: int64) -> none\n"
            "    func bump_get() -> int64\n") +
            """letx c: 0
letx k: 0
cycle while k <| 3: [
    letx z: bump(1)
    c = c + bump_get()
    k = k + 1
]
write("nonelet", c)
""")
        rc, out, err, allout = run_script(
            BIN, "t_gate4_nonelet.bx", {"BLOOMX_JIT_LOOP_STATS": "1"})
        ls = parse_stats(allout, "loop-jit")
        check(rc == 0 and out == "nonelet 6\n" and ls is not None and
              ls["compiled"] == 1 and ls["native"] == 1 and
              ls["fallback"] == 0 and ls["errors"] == 0,
              "Gate 4 none return letx and expression statements native",
              out + err + str(ls))

        # Caught errors inside native loops: len(none) and none passed to a
        # str parameter (from a NULL str-returning call).
        write("t_gate4_catch.bx", decl(
            "    func slen(s: str) -> int64\n"
            "    func pick_str(which: int64) -> str\n") +
            """letx c1: ""
letx c2: ""
letx i: 0
try: [
    cycle while i <| 1: [
        letx q: pick_str(2)
        letx r: len(q)
        i = i + 1
    ]
] catch e: [ c1 = e ]
write("c1", c1)
letx j: 0
try: [
    cycle while j <| 1: [
        letx q: pick_str(2)
        letx r: slen(q)
        j = j + 1
    ]
] catch e: [ c2 = e ]
write("c2", c2)
""")
        rc, out, err, allout = run_script(
            BIN, "t_gate4_catch.bx", {"BLOOMX_JIT_LOOP_STATS": "1"})
        ls = parse_stats(allout, "loop-jit")
        check(rc == 0 and
              out == ("c1 len() requires list or str\n"
                      "c2 foreign 'slen': argument 1 ('arg1') expects str, got none\n") and
              ls is not None and ls["compiled"] == 2 and
              ls["errors"] == 2 and ls["fallback"] == 0,
              "Gate 4 len(none) and none str-arg errors caught, exact VM text",
              out + err + str(ls))

        # Uncaught versions: same exact messages, nonzero exit.
        write("t_gate4_uncaught_len.bx", decl(
            "    func pick_str(which: int64) -> str\n") +
            """letx i: 0
cycle while i <| 1: [
    letx q: pick_str(2)
    letx r: len(q)
    i = i + 1
]
""")
        rc, out, err, allout = run_script(
            BIN, "t_gate4_uncaught_len.bx", {"BLOOMX_JIT_LOOP_STATS": "1"})
        ls = parse_stats(allout, "loop-jit")
        check(rc != 0 and "len() requires list or str" in allout and
              ls is not None and ls["compiled"] == 1 and ls["errors"] == 1 and
              ls["fallback"] == 0,
              "Gate 4 uncaught len(none) in native loop: exact VM message",
              out + err[:400] + str(ls))
        write("t_gate4_uncaught_arg.bx", decl(
            "    func slen(s: str) -> int64\n"
            "    func pick_str(which: int64) -> str\n") +
            """letx i: 0
cycle while i <| 1: [
    letx q: pick_str(2)
    letx r: slen(q)
    i = i + 1
]
""")
        rc, out, err, allout = run_script(
            BIN, "t_gate4_uncaught_arg.bx", {"BLOOMX_JIT_LOOP_STATS": "1"})
        ls = parse_stats(allout, "loop-jit")
        check(rc != 0 and
              "foreign 'slen': argument 1 ('arg1') expects str, got none" in allout and
              ls is not None and ls["compiled"] == 1 and ls["errors"] == 1 and
              ls["fallback"] == 0,
              "Gate 4 uncaught none str argument in native loop: exact VM message",
              out + err[:400] + str(ls))

        # Assigning a str to an outer (non-local) variable declines (Q2)
        # and runs in the VM with the same result.
        write("t_gate4_outer_assign.bx", decl(
            "    func pick_str(which: int64) -> str\n") +
            """letx s: "a"
letx i: 0
cycle while i <| 2: [
    s = pick_str(0)
    i = i + 1
]
write("s", s)
""")
        rc, out, err, allout = run_script(
            BIN, "t_gate4_outer_assign.bx", {"BLOOMX_JIT_LOOP_STATS": "1"})
        ls = parse_stats(allout, "loop-jit")
        check(rc == 0 and out == "s alpha\n" and ls is not None and
              ls["compiled"] == 0 and ls["fallback"] == 1 and
              ls["native"] == 0 and ls["errors"] == 0,
              "Gate 4 outer str assignment declines to VM identically",
              out + err + str(ls))

        # Q4 (Commit 4): a str call in a straight-line function body is
        # native now (the separate function-body parity commit).
        write("t_gate4_func_body.bx", decl(
            "    func slen(s: str) -> int64\n") +
            """func fb() -> int: [
    letx x: slen("bloomx")
    <~ x
]
write("fb", fb())
""")
        rc, out, err, allout = run_script(
            BIN, "t_gate4_func_body.bx", {"BLOOMX_JIT_FUNC_STATS": "1"})
        fs = parse_stats(allout, "func-jit")
        check(rc == 0 and out == "fb 6\n" and fs is not None and
              fs["compiled"] == 1 and fs["native"] == 1 and
              fs["fallback"] == 0 and fs["errors"] == 0,
              "Gate 4 str function-body call is native",
              out + err + str(fs))

        # Gate 4 (Commit 4): full function-body parity — str params and
        # returns (literal, borrowed param, foreign result, none / mixed),
        # none returns, owned NSTR locals with overwrite and a nested loop,
        # comparisons/len, caught error with a live owned local, none-return
        # letx/expr and ffi.errno().
        write("t_gate4_func_parity.bx", decl(
            "    func slen(s: str) -> int64\n"
            "    func pick_str(which: int64) -> str\n"
            "    func str_tail(s: str, off: int64) -> str\n"
            "    func set_errno(c: int64) -> int64\n"
            "    func bump(n: int64) -> none\n"
            "    func bump_get() -> int64\n") +
            """func f_lit() -> str: [ <~ "lit" ]
func f_arg(s: str) -> str: [ <~ s ]
func f_foreign(k: int64) -> str: [ <~ pick_str(k) ]
func f_none(k: int64) -> str: [
    if k == 0: [ <~ pick_str(0) ]
    <~ none
]
func f_noneonly() -> none: [ <~ none ]
func f_tail(s: str) -> str: [ <~ str_tail(s, 2) ]
func f_param(s: str, n: int64) -> int: [
    <~ len(s) + slen(s) + n
]
func f_owned() -> int: [
    letx q: pick_str(0)
    q = pick_str(1)
    <~ len(q) + slen(q)
]
func f_loop() -> int: [
    letx acc: 0
    letx i: 0
    letx q: pick_str(1)
    cycle while i <| 5: [
        q = pick_str(0)
        if i == 3: [ break ]
        acc = acc + len(q) + slen(q)
        i = i + 1
    ]
    acc = acc + len(q)
    <~ acc
]
func f_catch() -> int: [
    letx own: pick_str(0)
    letx ok: 0
    try: [ letx r: len(pick_str(2)) ] catch e: [ ok = 2 ]
    <~ len(own) + ok
]
func f_nonelet() -> int: [
    letx z: bump(1)
    letx w: bump(2)
    <~ bump_get()
]
func f_errno() -> int: [
    letx z: set_errno(22)
    <~ ffi.errno()
]
write("flit", f_lit() == "lit")
write("farg", f_arg("abc") == "abc")
write("ffore", f_foreign(0) == "alpha")
write("fforenone", f_foreign(2) == none)
write("fnone0", f_none(0) == "alpha")
write("fnone1", f_none(1) == none)
write("fnoneonly", f_noneonly() == none)
write("ftail", f_tail("bloomx") == "oomx")
write("fparam", f_param("bloomx", 3))
write("fowned", f_owned())
write("floop", f_loop())
write("fcatch", f_catch())
write("fnonelet", f_nonelet())
write("ferrno", f_errno())
""")
        rc, out, err, allout = run_script(
            BIN, "t_gate4_func_parity.bx", {"BLOOMX_JIT_FUNC_STATS": "1"})
        fs = parse_stats(allout, "func-jit")
        check(rc == 0 and out == (
            "flit true\nfarg true\nffore true\nfforenone true\n"
            "fnone0 true\nfnone1 true\nfnoneonly true\nftail true\n"
            "fparam 15\nfowned 8\nfloop 35\nfcatch 7\nfnonelet 3\n"
            "ferrno 22\n") and
              fs is not None and fs["compiled"] == 12 and
              fs["fallback"] == 0 and fs["errors"] == 0 and
              fs["native"] >= 12,
              "Gate 4 function-body str/none/errno parity stays native",
              out + err + str(fs))

        # Uncaught len(none) inside a native function body: exact VM
        # message, status 1, earlier output preserved.
        write("t_gate4_func_uncaught.bx", decl(
            "    func pick_str(which: int64) -> str\n") +
            """func ferr() -> int: [
    letx q: pick_str(2)
    <~ len(q)
]
write("before", 1)
write("x", ferr())
""")
        rc, out, err, allout = run_script(
            BIN, "t_gate4_func_uncaught.bx", {"BLOOMX_JIT_FUNC_STATS": "1"})
        fs = parse_stats(allout, "func-jit")
        check(rc != 0 and "before 1" in out and
              "len() requires list or str" in allout and
              fs is not None and fs["compiled"] == 1 and
              fs["errors"] == 1 and fs["fallback"] == 0,
              "Gate 4 uncaught len(none) in native function body: exact VM message",
              out + err[:400] + str(fs))

        # ── 6. rebinding a foreign name invalidates cached native code ────
        write("t_rebind_diff.bx", decl(
            "    func echo_i32(x: int32) -> int32\n") +
            'foreign ' + qalt + ': [\n'
            "    func dbl_i32(x: int32) -> int32\n"
            "]\n" +
            """func run() -> int: [
    letx acc: 0
    letx i: 0
    cycle while i <| 5: [
        acc = acc + echo_i32(i)
        i = i + 1
    ]
    <~ acc
]
write("first", run())
echo_i32 = dbl_i32
write("second", run())
write("third", run())
""")
        rc, out, err, allout = run_script(
            BIN, "t_rebind_diff.bx", {"BLOOMX_JIT_FUNC_STATS": "1"})
        fs = parse_stats(allout, "func-jit")
        check(rc == 0 and "first 10" in out and "second 20" in out and
              "third 20" in out,
              "rebinding foreign name calls the new function", out + err)
        check(fs is not None and fs["compiled"] == 1 and
              fs["native"] == 1 and fs["fallback"] == 2 and
              fs["errors"] == 0,
              "rebinding invalidates cached native function code", str(fs))

        write("t_rebind_same.bx", decl(
            "    func echo_i32(x: int32) -> int32\n") +
            """func run() -> int: [
    letx acc: 0
    letx i: 0
    cycle while i <| 5: [
        acc = acc + echo_i32(i)
        i = i + 1
    ]
    <~ acc
]
write("first", run())
echo_i32 = echo_i32
write("second", run())
""")
        rc, out, err, allout = run_script(
            BIN, "t_rebind_same.bx", {"BLOOMX_JIT_FUNC_STATS": "1"})
        fs = parse_stats(allout, "func-jit")
        check(rc == 0 and "first 10" in out and "second 10" in out and
              fs is not None and fs["compiled"] == 1 and
              fs["fallback"] == 0 and fs["native"] >= 2,
              "rebinding the same foreign function keeps native code",
              out + err + str(fs))

        # ── 7. P3: string concat in native function bodies ─────────────────
        concat_src = """
func cat(a, b) -> str: [ <~ a + b ]
func cat_tmp(a, b) -> any: [
    letx s: a + b
    <~ 1
]
func cat_len(a, b) -> any: [ <~ len(a + b) ]
func cat_cmp(a, b, c) -> any: [ <~ (a + b) == c ]
func cat_truthy(a, b) -> any: [
    if a + b: [ <~ 1 ]
    <~ 0
]
func cat_reassign(a, b, c) -> str: [
    letx s: a
    s = s + b
    s = s + c
    <~ s
]
func cat_loop(n, a, b) -> str: [
    letx s: ""
    letx i: 0
    cycle while i <| n: [
        s = s + a
        s = s + b
        i = i + 1
    ]
    <~ s
]
func cat_expr(a, b) -> any: [
    a + b
    <~ 7
]
func cat_lit(a) -> str: [ <~ a + "!" ]
"""
        concat_top = """
write("cat", cat("hello ", "world"))
write("tmp", cat_tmp("a", "b"))
write("len", cat_len("héllo", "wörld"))
write("cmpeq", cat_cmp("ab", "c", "abc"))
write("cmpne", cat_cmp("ab", "c", "abd"))
write("truthy1", cat_truthy("a", "b"))
write("truthy0", cat_truthy("", ""))
write("reassign", cat_reassign("a", "b", "c"))
write("loop", cat_loop(50, "ab", "c"))
write("expr", cat_expr("x", "y"))
write("lit", cat_lit("hi"))
letx acc: 0
letx i: 0
cycle while i <| 2000: [
    acc = acc + len(cat("ab", "cd"))
    i = i + 1
]
write("acc", acc)
"""
        write("t_concat.bx", concat_src + concat_top)
        rc, out, err, allout = run_script(
            BIN, "t_concat.bx", {"BLOOMX_JIT_FUNC_STATS": "1"})
        fs = parse_stats(allout, "func-jit")
        want_lines = ["cat hello world", "tmp 1", "len 10", "cmpeq true",
                      "cmpne false", "truthy1 1", "truthy0 0",
                      "reassign abc", "loop " + "abc" * 50,
                      "expr 7", "lit hi!", "acc 8000"]
        got = out.splitlines()
        check(rc == 0 and err.strip().startswith("func-jit:") and
              got == want_lines and fs is not None and fs["compiled"] >= 9
              and fs["errors"] == 0 and fs["fallback"] == 0 and
              fs["native"] >= 2000,
              "P3: string concat function bodies run native and give the "
              "expected results", out + err + str(fs))
        if VM_BIN and os.path.exists(VM_BIN):
            vrc, vout, verr, _ = run_script(VM_BIN, "t_concat.bx")
            check(vrc == rc and vout == out and verr == "",
                  "P3: native concat results identical to bytecode VM",
                  "rc %d/%d\n%s" % (vrc, rc, out[:300]))
        else:
            print("  SKIP  P3 bytecode-VM parity (no VM-only binary)")

        # P3 append: `s = s + tail` on a native str local must grow in place
        # like the VM's OP_APPEND (O(n) for a loop of appends) and still give
        # the VM's exact results when the buffer is shared (refs > 1), when
        # the slot holds an interned literal, and for `s = s + s`.
        write("t_concat_append.bx", """
func grow(n) -> str: [
    letx s: ""
    letx i: 0
    cycle while i <| n: [
        s = s + "x"
        s = s + "y"
        i = i + 1
    ]
    <~ s
]
func shared_s() -> str: [
    letx s: "a"
    letx t: s
    s = s + "b"
    s = s + "c"
    <~ s
]
func shared_t() -> any: [
    letx s: "a"
    letx t: s
    s = s + "b"
    s = s + "c"
    <~ t
]
func selfy() -> str: [
    letx s: "ab"
    s = s + s
    s = s + s
    <~ s
]
write("grow", len(grow(5000)))
write("grow2", grow(300))
write("shared_s", shared_s())
write("shared_t", shared_t())
write("self", selfy())
""")
        rc, out, err, allout = run_script(
            BIN, "t_concat_append.bx", {"BLOOMX_JIT_FUNC_STATS": "1"})
        fs = parse_stats(allout, "func-jit")
        want_app = ["grow 10000", "grow2 " + "xy" * 300, "shared_s abc",
                    "shared_t a", "self abababab"]
        check(rc == 0 and out.splitlines() == want_app and fs is not None and
              fs["compiled"] >= 4 and fs["errors"] == 0 and
              fs["fallback"] == 0,
              "P3: native append (grow in place, shared buffer, self-append) "
              "gives the expected results natively",
              out + err + str(fs))
        if VM_BIN and os.path.exists(VM_BIN):
            vrc, vout, verr, _ = run_script(VM_BIN, "t_concat_append.bx")
            check(vrc == rc and vout == out and verr == "",
                  "P3: native append results identical to bytecode VM",
                  "rc %d/%d\n%s" % (vrc, rc, out[:300]))

        # Error paths and shapes that must stay on the VM: none + str (a
        # foreign str-returning call that yields none), str + int and
        # int + str, nested concat and concat of a call result.
        write("t_concat_err.bx", decl(
            "    func pick_str(which: int64) -> str\n") + """
func cat(a, b) -> str: [ <~ a + b ]
func cat_none(a) -> any: [
    letx s: pick_str(2)
    <~ s + a
]
func cat_bad(a, n) -> any: [ <~ a + n ]
func cat_bad2(a, n) -> any: [ <~ n + a ]
func cat_nested(a, b, c) -> str: [ <~ (a + b) + c ]
func cat_call(a, b, c) -> str: [ <~ cat(a, b) + c ]
write("nested", cat_nested("a", "b", "c"))
write("call", cat_call("a", "b", "c"))
try: [ write("none", cat_none("x")) ] catch e: [ write("none-caught", e) ]
try: [ write("bad", cat_bad("a", 1)) ] catch e: [ write("bad-caught", e) ]
try: [ write("bad2", cat_bad2("a", 1)) ] catch e: [ write("bad2-caught", e) ]
write("after", cat("ok", "!"))
""")
        rc, out, err, allout = run_script(
            BIN, "t_concat_err.bx", {"BLOOMX_JIT_FUNC_STATS": "1"})
        fs = parse_stats(allout, "func-jit")
        msg = "type mismatch in binary operation"
        # write(name, value) prints "<name> " before evaluating value, so a
        # caught error leaves "<name> <caught key> <message>" on the line.
        want = ["nested abc", "call abc", "none none-caught " + msg,
                "bad bad-caught " + msg, "bad2 bad2-caught " + msg,
                "after ok!"]
        check(rc == 0 and out.splitlines() == want and fs is not None and
              fs["errors"] == 1 and fs["fallback"] >= 2,
              "P3: concat error paths and VM-fallback shapes are exact",
              out + err + str(fs))
        if VM_BIN and os.path.exists(VM_BIN):
            vrc, vout, verr, _ = run_script(VM_BIN, "t_concat_err.bx")
            check(vrc == rc and vout == out and verr == "",
                  "P3: concat error/fallback output identical to bytecode VM",
                  "rc %d/%d\n%s" % (vrc, rc, out[:300]))

        # Uncaught errors: one raised by native concat code (none operand),
        # one raised by the VM after a typecheck decline (str + int).
        write("t_concat_uncaught_none.bx", decl(
            "    func pick_str(which: int64) -> str\n") + """
func cat_none(a) -> any: [
    letx s: pick_str(2)
    <~ s + a
]
write("before", "ok")
write("res", cat_none("x"))
write("never", "reached")
""")
        write("t_concat_uncaught_mixed.bx", """
func cat_bad(a, n) -> any: [ <~ a + n ]
write("before", "ok")
write("res", cat_bad("a", 1))
write("never", "reached")
""")
        for name, key, want_errors, want_fallback in (
                ("t_concat_uncaught_none.bx", "none", 1, 0),
                ("t_concat_uncaught_mixed.bx", "mixed", 0, 1)):
            rc, out, err, allout = run_script(
                BIN, name, {"BLOOMX_JIT_FUNC_STATS": "1"})
            fs = parse_stats(allout, "func-jit")
            ok = (rc != 0 and out == "before ok\nres " and msg in allout and
                  fs is not None and fs["errors"] == want_errors and
                  fs["fallback"] == want_fallback)
            if VM_BIN and os.path.exists(VM_BIN):
                vrc, vout, verr, vall = run_script(VM_BIN, name)
                # The JIT stderr adds one "func-jit: ..." stats line; drop
                # any such line and everything else must match the VM.
                jerr = "".join(l for l in err.splitlines(True)
                               if not l.startswith("func-jit:"))
                ok = ok and vrc == rc and vout == out and verr == jerr
            check(ok, "P3: uncaught %s concat type error matches VM "
                  "(message, position, exit code)" % key,
                  "rc=%d out=%r fs=%s err=%s" % (rc, out, fs, err[:400]))

        # ── 8. -DBLOOMX_JIT_FLOAT=0 build ─────────────────────────────────
        write("t_nofloat.bx", decl(
            "    func echo_i32(x: int32) -> int32\n"
            "    func add_f64(a: float64, b: float64) -> float64\n") +
            """letx a: 0
letx i: 0
cycle while i <| 5: [
    a = a + echo_i32(i)
    i = i + 1
]
write("int", a)
letx b: 0.0
letx j: 0
cycle while j <| 5: [
    b = b + add_f64(1.5, 2.25)
    j = j + 1
]
write("flt", b)
""")
        rc, out, err, allout = run_script(
            BIN, "t_nofloat.bx", {"BLOOMX_JIT_LOOP_STATS": "1"})
        ls = parse_stats(allout, "loop-jit")
        check(rc == 0 and "int 10" in out and "flt 18.75" in out and
              ls is not None and ls["compiled"] == 2 and
              ls["native"] == 2 and ls["fallback"] == 0,
              "default build: int and float FFI loops both native",
              out + err + str(ls))

        if NOFLOAT_BIN and os.path.exists(NOFLOAT_BIN):
            rc, out, err, allout = run_script(
                NOFLOAT_BIN, "t_nofloat.bx", {"BLOOMX_JIT_LOOP_STATS": "1"})
            ls = parse_stats(allout, "loop-jit")
            check(rc == 0 and "int 10" in out and "flt 18.75" in out and
                  ls is not None and ls["compiled"] == 1 and
                  ls["native"] == 1 and ls["fallback"] == 1,
                  "BLOOMX_JIT_FLOAT=0: float FFI loop falls back to VM",
                  out + err + str(ls))

            rc, out, err, allout = run_script(
                NOFLOAT_BIN, "t_range_loop.bx",
                {"BLOOMX_JIT_LOOP_STATS": "1"})
            ls = parse_stats(allout, "loop-jit")
            check(rc != 0 and RANGE_MSG in allout and ls is not None and
                  ls["compiled"] == 1 and ls["errors"] == 1 and
                  ls["fallback"] == 0,
                  "BLOOMX_JIT_FLOAT=0: int32 range error still native",
                  allout[:300] + str(ls))
        else:
            print("  SKIP  BLOOMX_JIT_FLOAT=0 checks (no second binary)")
    finally:
        shutil.rmtree(TMP, ignore_errors=True)

    print("\n  Results: %d passed, %d failed" % (passes, fails))
    return 0 if fails == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
