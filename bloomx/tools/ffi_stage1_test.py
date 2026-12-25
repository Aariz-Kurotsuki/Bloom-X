#!/usr/bin/env python3
"""FFI Stage 1 tests (libm proof of concept).

Covers the three-file method (bridge module + main), plain/selective/namespaced
resonate, all Stage-1 FFI types, copy-in/copy-out behaviour, every catchable
error case, compile-time rejection of bad declarations, and the .bxc cache.

Usage: ffi_stage1_test.py ./bloomx
"""
import os
import shutil
import subprocess
import sys
import tempfile

BIN = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else "./bloomx")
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


DEFAULT_CACHE = None


def base_env(extra=None):
    env = dict(os.environ)
    for k in ("BLOOMX_CACHE_DIR", "BLOOMX_NO_CACHE", "BLOOMX_CACHE_DEBUG",
              "BLOOMX_HISTORY_FILE"):
        env.pop(k, None)
    env["NO_COLOR"] = "1"
    if DEFAULT_CACHE:
        env["BLOOMX_CACHE_DIR"] = DEFAULT_CACHE
    if extra:
        env.update(extra)
    return env


def run(args, env=None, timeout=20):
    p = subprocess.run([BIN] + args, env=env or base_env(),
                       capture_output=True, text=True, timeout=timeout)
    return p.returncode, p.stdout, p.stderr


def write(path, text):
    with open(path, "w") as f:
        f.write(text)


HELPER_C = r"""
#include <errno.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

int32_t bx_t_abs32(int32_t v) { return v < 0 ? -v : v; }
int64_t bx_t_lround64(double x) { return (int64_t)lround(x); }
float   bx_t_cosf(float x) { return cosf(x); }
float   bx_t_powf(float a, float b) { return powf(a, b); }
bool    bx_t_is_hello(const char *s) { return strcmp(s, "hello") == 0; }
int64_t bx_t_strlen(const char *s) { return (int64_t)strlen(s); }
int32_t bx_t_str_touch(char *s) { s[0] = 'X'; return (int32_t)strlen(s); }
bool    bx_t_bool_not(bool b) { return !b; }

/* Gate 2: str returns, none returns, errno, edge numbers. */
const char *bx_t_greet(void) { return "hello from C"; }
/* Test-fixture owned heap string: the FFI copies bytes out and does not take
   ownership of a C-returned string, so the fixture releases its own allocation
   on the next call and at process exit (keeps LSan clean). */
static char *bx_t_last_heap = NULL;
__attribute__((destructor)) static void bx_t_free_heap(void) { free(bx_t_last_heap); }
char *bx_t_heap_greet(void) {
    free(bx_t_last_heap);
    bx_t_last_heap = strdup("heap hello");
    return bx_t_last_heap;
}
const char *bx_t_maybe(int64_t which) {
    if (which == 0) return NULL;
    if (which == 1) return "";
    if (which == 2) return "ab\0cd";
    return "plain";
}
const char *bx_t_from_offset(const char *s, int64_t off) { return s + off; }
int64_t bx_t_find(const char *s, int64_t c) {
    const char *p = strchr(s, (int)c);
    return p ? (int64_t)(p - s) : -1;
}
int64_t bx_t_counter = 0;
void bx_t_bump(int64_t n) { bx_t_counter += n; }
int64_t bx_t_counter_get(void) { return bx_t_counter; }
int64_t bx_t_set_errno(int64_t code) { errno = (int)code; return 42; }
int64_t bx_t_set_errno_ret(int64_t code) { errno = (int)code; return errno; }
int64_t bx_t_echo_i64(int64_t x) { return x; }
int32_t bx_t_echo_i32(int32_t x) { return x; }
float   bx_t_echo_f32(float x) { return x; }
double  bx_t_echo_f64(double x) { return x; }
int64_t bx_t_bits64(double x) { int64_t b; memcpy(&b, &x, 8); return b; }
double  bx_t_from_bits64(int64_t b) { double x; memcpy(&x, &b, 8); return x; }
int64_t bx_t_bits32(float x) { int32_t b; memcpy(&b, &x, 4); return (int64_t)b; }
float   bx_t_from_bits32(int64_t b) { int32_t r = (int32_t)b; float x; memcpy(&x, &r, 4); return x; }
int64_t bx_t_is_nan(double x) { return x != x; }
int64_t bx_t_inf_sign(double x) { return isinf(x) ? (x > 0 ? 1 : -1) : 0; }
"""


def main():
    global DEFAULT_CACHE
    tmp = tempfile.mkdtemp(prefix="bx_ffi_")
    DEFAULT_CACHE = os.path.join(tmp, "default_cache")
    os.makedirs(DEFAULT_CACHE, exist_ok=True)
    try:
        lib = os.path.join(tmp, "libbxtest.so")
        csrc = os.path.join(tmp, "bxtest.c")
        write(csrc, HELPER_C)
        cc = subprocess.run(["gcc", "-shared", "-fPIC", "-O2", "-o", lib,
                             csrc, "-lm"], capture_output=True, text=True)
        if cc.returncode != 0:
            print("  SKIP  helper library build failed: " + cc.stderr.strip())
            return 1
        qlib = '"' + lib + '"'

        # ── 1. plain resonate: libm cos/sin/sqrt/pow ────────────────────────
        write(os.path.join(tmp, "math_bridge.bx"),
              'foreign "libm.so": [\n'
              '  func cos(x: float64) -> float64\n'
              '  func sin(x: float64) -> float64\n'
              '  func sqrt(x: float64) -> float64\n'
              '  func pow(x: float64, y: float64) -> float64\n'
              ']\n')
        write(os.path.join(tmp, "t_plain.bx"),
              'resonate "math_bridge.bx"\n'
              'write(cos(0.0))\n'
              'write(sin(0.0))\n'
              'write(sqrt(4.0))\n'
              'write(pow(2.0, 3.0))\n'
              'write(sqrt(2.0))\n')
        p = subprocess.run([BIN, "t_plain.bx"], cwd=tmp, env=base_env(),
                           capture_output=True, text=True)
        lines = p.stdout.splitlines()
        check(p.returncode == 0 and len(lines) == 5 and
              lines[0] == "1.0" and lines[1] == "0.0" and
              lines[2] == "2.0" and lines[3] == "8.0" and
              lines[4].startswith("1.41421356"),
              "plain resonate: libm cos/sin/sqrt/pow", p.stdout + p.stderr)

        # ── 2. selective resonate ───────────────────────────────────────────
        write(os.path.join(tmp, "t_sel.bx"),
              'resonate cos, sqrt from "math_bridge.bx"\n'
              'write(cos(0.0))\n'
              'write(sqrt(9.0))\n')
        p = subprocess.run([BIN, "t_sel.bx"], cwd=tmp, env=base_env(),
                           capture_output=True, text=True)
        check(p.returncode == 0 and p.stdout == "1.0\n3.0\n",
              "selective resonate", p.stdout + p.stderr)

        # ── 3. namespaced resonate ──────────────────────────────────────────
        write(os.path.join(tmp, "t_ns.bx"),
              'resonate "math_bridge.bx" as m\n'
              'write(m.cos(0.0))\n'
              'write(m.pow(2.0, 4.0))\n')
        p = subprocess.run([BIN, "t_ns.bx"], cwd=tmp, env=base_env(),
                           capture_output=True, text=True)
        check(p.returncode == 0 and p.stdout == "1.0\n16.0\n",
              "namespaced resonate", p.stdout + p.stderr)

        # ── 4. all FFI types through the helper library ─────────────────────
        write(os.path.join(tmp, "types_bridge.bx"),
              'foreign ' + qlib + ': [\n'
              '  func bx_t_abs32(x: int32) -> int32\n'
              '  func bx_t_lround64(x: float64) -> int64\n'
              '  func bx_t_cosf(x: float32) -> float32\n'
              '  func bx_t_powf(x: float32, y: float32) -> float32\n'
              '  func bx_t_is_hello(s: str) -> bool\n'
              '  func bx_t_strlen(s: str) -> int64\n'
              '  func bx_t_str_touch(s: str) -> int32\n'
              '  func bx_t_bool_not(b: bool) -> bool\n'
              ']\n')
        write(os.path.join(tmp, "t_types.bx"),
              'resonate "types_bridge.bx"\n'
              'write(bx_t_abs32(-5))\n'
              'write(bx_t_abs32(7))\n'
              'write(bx_t_lround64(2.6))\n'
              'write(bx_t_cosf(0.0))\n'
              'write(bx_t_powf(2.0, 3.0))\n'
              'write(bx_t_is_hello("hello"))\n'
              'write(bx_t_is_hello("nope"))\n'
              'write(bx_t_strlen("bloomx"))\n'
              'letx s: "hello"\n'
              'write(bx_t_str_touch(s))\n'
              'write(s)\n'
              'write(bx_t_bool_not(true))\n'
              'write(bx_t_bool_not(false))\n'
              'letx x: 3\n'
              'write(bx_t_abs32(x + 4))\n')
        p = subprocess.run([BIN, "t_types.bx"], cwd=tmp, env=base_env(),
                           capture_output=True, text=True)
        want = ["5", "7", "3", "1.0", "8.0", "true", "false", "6",
                "5", "hello", "false", "true", "7"]
        check(p.returncode == 0 and p.stdout.splitlines() == want,
              "all Stage-1 types (int32/int64/float32/float64/bool/str arg)",
              p.stdout + p.stderr)

        # ── 5. missing library: catchable at resonate ──────────────────────
        write(os.path.join(tmp, "nofile_bridge.bx"),
              'foreign "libdefinitely_missing_bx.so": [\n'
              '  func cos(x: float64) -> float64\n'
              ']\n')
        write(os.path.join(tmp, "t_nolib.bx"),
              'try: [\n'
              '  resonate "nofile_bridge.bx"\n'
              '  write("NOT CAUGHT")\n'
              '] catch e: [\n'
              '  write("caught")\n'
              '  write(e)\n'
              ']\n'
              'write("after")\n')
        p = subprocess.run([BIN, "t_nolib.bx"], cwd=tmp, env=base_env(),
                           capture_output=True, text=True)
        check(p.returncode == 0 and "caught" in p.stdout and
              "cannot load library" in p.stdout and
              "libdefinitely_missing_bx.so" in p.stdout and
              "NOT CAUGHT" not in p.stdout and p.stdout.endswith("after\n"),
              "missing library caught at resonate", p.stdout + p.stderr)

        # ── 6. missing function in an existing library ─────────────────────
        write(os.path.join(tmp, "nofunc_bridge.bx"),
              'foreign "libm.so": [\n'
              '  func bx_no_such_function_xyz(x: float64) -> float64\n'
              ']\n')
        write(os.path.join(tmp, "t_nofunc.bx"),
              'try: [\n'
              '  resonate "nofunc_bridge.bx"\n'
              '  write("NOT CAUGHT")\n'
              '] catch e: [\n'
              '  write("caught")\n'
              '  write(e)\n'
              ']\n')
        p = subprocess.run([BIN, "t_nofunc.bx"], cwd=tmp, env=base_env(),
                           capture_output=True, text=True)
        check(p.returncode == 0 and "caught" in p.stdout and
              "not found in library" in p.stdout and
              "bx_no_such_function_xyz" in p.stdout and "NOT CAUGHT" not in p.stdout,
              "missing function caught at resonate", p.stdout + p.stderr)

        # ── 7. wrong argument count / type at call site ────────────────────
        write(os.path.join(tmp, "t_args.bx"),
              'resonate "types_bridge.bx"\n'
              'try: [ bx_t_abs32() ] catch e: [ write("few: " + e) ]\n'
              'try: [ bx_t_abs32(1, 2) ] catch e: [ write("many: " + e) ]\n'
              'try: [ bx_t_abs32(1.5) ] catch e: [ write("i32: " + e) ]\n'
              'try: [ bx_t_abs32(3000000000) ] catch e: [ write("range: " + e) ]\n'
              'try: [ bx_t_abs32("x") ] catch e: [ write("i32s: " + e) ]\n'
              'try: [ bx_t_cosf("x") ] catch e: [ write("f32: " + e) ]\n'
              'try: [ bx_t_cosf(1) ] catch e: [ write("f32i: " + e) ]\n'
              'try: [ bx_t_lround64(1) ] catch e: [ write("f64i: " + e) ]\n'
              'try: [ bx_t_strlen(12) ] catch e: [ write("str: " + e) ]\n'
              'try: [ bx_t_bool_not(1) ] catch e: [ write("bool: " + e) ]\n'
              'try: [ bx_t_abs32(-3) ] catch e: [ write("BAD") ]\n'
              'write(bx_t_abs32(-3))\n')
        p = subprocess.run([BIN, "t_args.bx"], cwd=tmp, env=base_env(),
                           capture_output=True, text=True)
        o = p.stdout
        check(p.returncode == 0 and "few: wrong number of arguments" in o and
              "many: wrong number of arguments" in o,
              "wrong argument count caught", o + p.stderr)
        check("expects int32, got float" in o and
              "out of range for int32" in o and
              "expects int32, got str" in o,
              "int32 type/range checks", o + p.stderr)
        check("expects float32, got str" in o and
              "expects float32, got int" in o and
              "expects float64, got int" in o,
              "float32/float64 type checks", o + p.stderr)
        check("expects str, got int" in o and "expects bool, got int" in o,
              "str/bool type checks", o + p.stderr)
        check("BAD" not in o and o.rstrip().splitlines()[-1] == "3",
              "valid call still works after caught errors", o + p.stderr)

        # ── 8. compile-time declaration errors (catchable via resonate) ────
        bad_decls = [
            ("bad_type", '  func f(x: int128) -> float64\n', "invalid parameter type"),
            ("none_arg", '  func f(x: none) -> int32\n', "'none' is only valid as a return type"),
            ("void_ret", '  func f(x: int32) -> void\n', "use 'none'"),
            ("too_many", '  func f(a: int32, b: int32, c: int32, d: int32, '
                         'e: int32, g: int32, h: int32) -> int32\n',
             "at most 6 parameters"),
            ("bad_ret",  '  func f(x: int32) -> nothing\n', "invalid return type"),
            ("no_arrow", '  func f(x: int32)\n', "explicit '-> type'"),
            ("with_body", '  func f(x: int32) -> int32: [ <~ x ]\n', "declares no body"),
            ("dup",      '  func f(x: int32) -> int32\n  func f(y: int32) -> int32\n',
             "duplicate foreign function"),
        ]
        for name, body, needle in bad_decls:
            write(os.path.join(tmp, name + "_bridge.bx"),
                  'foreign "libm.so": [\n' + body + ']\n')
            write(os.path.join(tmp, "t_" + name + ".bx"),
                  'try: [\n'
                  '  resonate "' + name + '_bridge.bx"\n'
                  '  write("NOT CAUGHT")\n'
                  '] catch e: [\n'
                  '  write("caught: " + e)\n'
                  ']\n')
            p = subprocess.run([BIN, "t_" + name + ".bx"], cwd=tmp, env=base_env(),
                               capture_output=True, text=True)
            check(p.returncode == 0 and "caught:" in p.stdout and
                  needle in p.stdout and "NOT CAUGHT" not in p.stdout,
                  "declaration rejected: " + name, p.stdout + p.stderr)

        # ── 9. inline single-file form and rejection contexts ──────────────
        write(os.path.join(tmp, "t_inline.bx"),
              'foreign "libm.so": [\n'
              '  func cos(x: float64) -> float64\n'
              '  func sin(x: float64) -> float64\n'
              '  func sqrt(x: float64) -> float64\n'
              '  func pow(x: float64, y: float64) -> float64\n'
              ']\n'
              'write(cos(0.0))\n'
              'write(sin(0.0))\n'
              'write(sqrt(4.0))\n'
              'write(pow(2.0, 10.0))\n')
        p = subprocess.run([BIN, "t_inline.bx"], cwd=tmp, env=base_env(),
                           capture_output=True, text=True)
        check(p.returncode == 0 and p.stdout == "1.0\n0.0\n2.0\n1024.0\n",
              "inline single-file foreign works (libm)", p.stdout + p.stderr)

        write(os.path.join(tmp, "t_inline_types.bx"),
              'foreign ' + qlib + ': [\n'
              '  func bx_t_abs32(x: int32) -> int32\n'
              '  func bx_t_lround64(x: float64) -> int64\n'
              '  func bx_t_powf(x: float32, y: float32) -> float32\n'
              '  func bx_t_is_hello(s: str) -> bool\n'
              '  func bx_t_str_touch(s: str) -> int32\n'
              '  func bx_t_bool_not(b: bool) -> bool\n'
              ']\n'
              'write(bx_t_abs32(-5))\n'
              'write(bx_t_lround64(2.6))\n'
              'write(bx_t_powf(2.0, 3.0))\n'
              'write(bx_t_is_hello("hello"))\n'
              'letx s: "hello"\n'
              'write(bx_t_str_touch(s))\n'
              'write(s)\n'
              'write(bx_t_bool_not(true))\n')
        p = subprocess.run([BIN, "t_inline_types.bx"], cwd=tmp, env=base_env(),
                           capture_output=True, text=True)
        check(p.returncode == 0 and p.stdout.splitlines() ==
              ["5", "3", "8.0", "true", "5", "hello", "false"],
              "inline single-file all types (int32/int64/float32/bool/str)",
              p.stdout + p.stderr)

        write(os.path.join(tmp, "t_inline_nolib.bx"),
              'foreign "libdefinitely_missing_bx.so": [\n'
              '  func cos(x: float64) -> float64\n'
              ']\n'
              'write(cos(0.0))\n')
        p = subprocess.run([BIN, "t_inline_nolib.bx"], cwd=tmp, env=base_env(),
                           capture_output=True, text=True)
        check(p.returncode != 0 and "cannot load library" in (p.stdout + p.stderr)
              and "libdefinitely_missing_bx.so" in (p.stdout + p.stderr),
              "inline missing library is a clean error", p.stdout + p.stderr)

        write(os.path.join(tmp, "t_inline_bad.bx"),
              'foreign "libm.so": [\n  func f(x: int128) -> float64\n]\n')
        p = subprocess.run([BIN, "t_inline_bad.bx"], cwd=tmp, env=base_env(),
                           capture_output=True, text=True)
        check(p.returncode != 0 and "invalid parameter type" in
              (p.stdout + p.stderr),
              "inline declaration rejected", p.stdout + p.stderr)

        write(os.path.join(tmp, "t_inline_fn.bx"),
              'func g() -> float64: [\n'
              '  foreign "libm.so": [ func cos(x: float64) -> float64 ]\n'
              '  <~ 0.0\n'
              ']\n'
              'write(g())\n')
        p = subprocess.run([BIN, "t_inline_fn.bx"], cwd=tmp, env=base_env(),
                           capture_output=True, text=True)
        check(p.returncode != 0 and "must be at top level" in
              (p.stdout + p.stderr),
              "inline foreign rejected inside function", p.stdout + p.stderr)

        write(os.path.join(tmp, "t_eval.bx"),
              'try: [\n'
              '  eval("foreign \\"libm.so\\": [ func cos(x: float64) -> float64 ]")\n'
              '  write("NOT CAUGHT")\n'
              '] catch e: [ write("caught: " + e) ]\n')
        p = subprocess.run([BIN, "t_eval.bx"], cwd=tmp, env=base_env(),
                           capture_output=True, text=True)
        check(p.returncode == 0 and "caught:" in p.stdout and
              "not allowed in eval()" in p.stdout and "NOT CAUGHT" not in p.stdout,
              "foreign rejected in eval()", p.stdout + p.stderr)

        p = subprocess.run([BIN], cwd=tmp, env=base_env(),
                           input='foreign "libm.so": [ func cos(x: float64) -> float64 ]\n',
                           capture_output=True, text=True, timeout=20)
        check("not allowed in eval() or the REPL" in (p.stdout + p.stderr),
              "foreign rejected in REPL", p.stdout + p.stderr)

        write(os.path.join(tmp, "nested_bridge.bx"),
              'func g() -> float64: [\n'
              '  foreign "libm.so": [ func cos(x: float64) -> float64 ]\n'
              '  <~ 0.0\n'
              ']\n')
        write(os.path.join(tmp, "t_nested.bx"),
              'try: [\n  resonate "nested_bridge.bx"\n  write("NOT CAUGHT")\n'
              '] catch e: [ write("caught: " + e) ]\n')
        p = subprocess.run([BIN, "t_nested.bx"], cwd=tmp, env=base_env(),
                           capture_output=True, text=True)
        check(p.returncode == 0 and "caught:" in p.stdout and
              "must be at top level" in p.stdout,
              "foreign rejected inside function (bridge)", p.stdout + p.stderr)

        # ── 9b. Gate 2: -> str, -> none, ffi.errno(), edge numbers ─────────
        write(os.path.join(tmp, "t_gate2.bx"),
              'foreign ' + qlib + ': [\n'
              '  func bx_t_greet() -> str\n'
              '  func bx_t_heap_greet() -> str\n'
              '  func bx_t_maybe(which: int64) -> str\n'
              '  func bx_t_from_offset(s: str, off: int64) -> str\n'
              '  func bx_t_find(s: str, c: int64) -> int64\n'
              '  func bx_t_bump(n: int64) -> none\n'
              '  func bx_t_counter_get() -> int64\n'
              '  func bx_t_set_errno(code: int64) -> int64\n'
              '  func bx_t_set_errno_ret(code: int64) -> int64\n'
              '  func bx_t_echo_i64(x: int64) -> int64\n'
              '  func bx_t_echo_i32(x: int32) -> int32\n'
              '  func bx_t_echo_f32(x: float32) -> float32\n'
              '  func bx_t_echo_f64(x: float64) -> float64\n'
              '  func bx_t_bits64(x: float64) -> int64\n'
              '  func bx_t_from_bits64(b: int64) -> float64\n'
              '  func bx_t_bits32(x: float32) -> int64\n'
              '  func bx_t_from_bits32(b: int64) -> float32\n'
              '  func bx_t_is_nan(x: float64) -> int64\n'
              '  func bx_t_inf_sign(x: float64) -> int64\n'
              ']\n'
              'write("greet", bx_t_greet())\n'
              'write("heap", bx_t_heap_greet())\n'
              'letx n: bx_t_maybe(0)\n'
              'write("null", n == none, type(n))\n'
              'letx em: bx_t_maybe(1)\n'
              'write("empty", em == "", len(em))\n'
              'letx nz: bx_t_maybe(2)\n'
              'write("nul", nz, len(nz))\n'
              'write("offset", bx_t_from_offset("abcdef", 2))\n'
              'write("find", bx_t_find("and", 100), bx_t_find("xyz", 120))\n'
              'write("err0", ffi.errno())\n'
              'write("err1", bx_t_set_errno_ret(22), ffi.errno())\n'
              'bx_t_set_errno(13)\n'
              'write("err2", ffi.errno())\n'
              'write("err3", bx_t_counter_get(), ffi.errno())\n'
              'letx v: bx_t_bump(3)\n'
              'write("bump", v == none, bx_t_counter_get())\n'
              'write("i64", bx_t_echo_i64(-9223372036854775807), bx_t_echo_i64(9223372036854775807))\n'
              'write("i32", bx_t_echo_i32(-2147483648), bx_t_echo_i32(2147483647))\n'
              'write("nan", bx_t_is_nan(bx_t_from_bits64(9221120237041090560)))\n'
              'write("inf", bx_t_inf_sign(bx_t_from_bits64(9218868437227405312)), '
              'bx_t_inf_sign(bx_t_from_bits64(-4503599627370496)))\n'
              'write("dbl", bx_t_echo_f64(1.5), bx_t_bits64(bx_t_echo_f64(1.5)))\n'
              'write("f32", bx_t_echo_f32(1.5), '
              'bx_t_bits32(bx_t_echo_f32(bx_t_from_bits32(2139095040))), '
              'bx_t_bits32(bx_t_echo_f32(bx_t_from_bits32(-8388608))))\n'
              'write("f32nan", bx_t_bits32(bx_t_echo_f32(bx_t_from_bits32(4194304))))\n')
        want_g2 = [
            "greet hello from C",
            "heap heap hello",
            "null true none",
            "empty true 0",
            "nul ab 2",
            "offset cdef",
            "find 2 0",
            "err0 0",
            "err1 22 22",
            "err2 13",
            "err3 0 0",
            "bump true 3",
            "i64 -9223372036854775807 9223372036854775807",
            "i32 -2147483648 2147483647",
            "nan 1",
            "inf 1 -1",
            "dbl 1.5 4609434218613702656",
            "f32 1.5 2139095040 -8388608",
            "f32nan 4194304",
        ]
        pj = subprocess.run([BIN, "t_gate2.bx"], cwd=tmp,
                            env=base_env({"BLOOMX_JIT": "1"}),
                            capture_output=True, text=True)
        pv = subprocess.run([BIN, "t_gate2.bx"], cwd=tmp,
                            env=base_env({"BLOOMX_JIT": "0"}),
                            capture_output=True, text=True)
        check(pj.returncode == 0 and pv.returncode == 0 and
              pj.stdout.splitlines() == want_g2 and pv.stdout == pj.stdout,
              "Gate 2: str/none returns, ffi.errno, edge numbers (JIT == VM == expected)",
              pj.stdout + pj.stderr + pv.stdout + pv.stderr)

        write(os.path.join(tmp, "t_gate2_badns.bx"),
              'write("x")\nffi.nope()\n')
        p = subprocess.run([BIN, "t_gate2_badns.bx"], cwd=tmp, env=base_env(),
                           capture_output=True, text=True)
        check(p.returncode != 0 and "unknown builtin 'ffi.nope'" in (p.stdout + p.stderr),
              "unknown ffi.* builtin is a clean compile error", p.stdout + p.stderr)

        # ── 10. .bxc cache warm/cold parity for a bridge module ────────────
        cdir = os.path.join(tmp, "cache")
        os.makedirs(cdir, exist_ok=True)
        env_cache = base_env({"BLOOMX_CACHE_DIR": cdir, "BLOOMX_CACHE_DEBUG": "1"})
        p1 = subprocess.run([BIN, "t_plain.bx"], cwd=tmp, env=env_cache,
                            capture_output=True, text=True)
        p2 = subprocess.run([BIN, "t_plain.bx"], cwd=tmp, env=env_cache,
                            capture_output=True, text=True)
        p3 = subprocess.run([BIN, "t_types.bx"], cwd=tmp, env=env_cache,
                            capture_output=True, text=True)
        p4 = subprocess.run([BIN, "t_types.bx"], cwd=tmp, env=env_cache,
                            capture_output=True, text=True)
        l1 = p1.stdout.splitlines()
        check(p1.returncode == 0 and p2.returncode == 0 and
              p1.stdout == p2.stdout and l1[:4] == ["1.0", "0.0", "2.0", "8.0"] and
              len(l1) == 5 and l1[4].startswith("1.41421356"),
              "bxcache cold/warm parity (libm bridge)",
              p1.stdout + p1.stderr + p2.stderr)
        check(p3.returncode == 0 and p4.returncode == 0 and
              p3.stdout == p4.stdout == "\n".join(want) + "\n",
              "bxcache cold/warm parity (types bridge)",
              p3.stdout + p4.stdout + p3.stderr + p4.stderr)
        # second run should report cached ASTs for both files
        check("bxcache: cache hit" in p2.stderr or "hit" in p2.stderr.lower(),
              "bxcache warm run is a cache hit", p2.stderr)
        ci1 = subprocess.run([BIN, "t_inline.bx"], cwd=tmp, env=env_cache,
                             capture_output=True, text=True)
        ci2 = subprocess.run([BIN, "t_inline.bx"], cwd=tmp, env=env_cache,
                             capture_output=True, text=True)
        check(ci1.returncode == 0 and ci2.returncode == 0 and
              ci1.stdout == ci2.stdout == "1.0\n0.0\n2.0\n1024.0\n" and
              ("cache hit" in ci2.stderr or "hit" in ci2.stderr.lower()),
              "bxcache cold/warm parity (inline script)",
              ci1.stdout + ci1.stderr + ci2.stderr)

        # ── 11. help() on a foreign function does not crash ────────────────
        write(os.path.join(tmp, "t_help.bx"),
              'resonate "math_bridge.bx"\n'
              'help(cos)\n'
              'write(cos(0.0))\n')
        p = subprocess.run([BIN, "t_help.bx"], cwd=tmp, env=base_env(),
                           capture_output=True, text=True)
        check(p.returncode == 0 and p.stdout.rstrip().endswith("1.0"),
              "help() on foreign function", p.stdout + p.stderr)

        # ── 12. leaked handle/refcount loop under repeated calls ───────────
        write(os.path.join(tmp, "t_loop.bx"),
              'resonate "math_bridge.bx"\n'
              'resonate "types_bridge.bx"\n'
              'letx total: 0.0\n'
              'cycle 2000: [\n'
              '  total = total + cos(0.0) + bx_t_powf(2.0, 2.0)\n'
              '  letx t: bx_t_strlen("abcd")\n'
              '  total = total + t\n'
              ']\n'
              'write(total)\n')
        p = subprocess.run([BIN, "t_loop.bx"], cwd=tmp, env=base_env(),
                           capture_output=True, text=True)
        check(p.returncode == 0 and p.stdout.strip() == "18000.0",
              "repeated foreign calls in a loop", p.stdout + p.stderr)

        # ── 13. foreign function kept in a list/map: refcount survives ─────
        write(os.path.join(tmp, "t_ref.bx"),
              'resonate "math_bridge.bx"\n'
              'letx fns: /[cos]\n'
              'letx f: fns[0]\n'
              'write(f(0.0))\n'
              'letx m: #{"c": cos}\n'
              'letx g: m["c"]\n'
              'write(g(0.0))\n'
              'write(cos(0.0))\n')
        p = subprocess.run([BIN, "t_ref.bx"], cwd=tmp, env=base_env(),
                           capture_output=True, text=True)
        check(p.returncode == 0 and p.stdout == "1.0\n1.0\n1.0\n",
              "foreign function stored in list/map", p.stdout + p.stderr)

    finally:
        shutil.rmtree(tmp, ignore_errors=True)

    print("\n  Results: %d passed, %d failed" % (passes, fails))
    return 0 if fails == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
