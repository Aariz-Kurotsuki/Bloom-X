#!/usr/bin/env python3
"""Tests for tools/ffi_header.py (Stage 4.1 header mini-parser)."""
import os
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BIN = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else os.path.join(ROOT, "bloomx"))
TOOL = os.path.join(ROOT, "tools", "ffi_header.py")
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


HDR = r"""
#include <stdint.h>
/* exported helper prototypes */
extern "C" {
typedef struct { int x; } Thing;
int32_t add_i32(int32_t a, int32_t b);
double scale(double x, float k);
const char *greet(const char *name);
void set_val(int32_t *out, int32_t v);
void reset_state(void);
int bad_complex(Thing *t);
int skip_ptr(const int32_t *arr, int32_t n);
int skip_var(int n, ...);
}
"""

C = r"""
#include <stdint.h>
#include <string.h>
int32_t add_i32(int32_t a, int32_t b) { return a + b; }
double scale(double x, float k) { return x * (double)k; }
const char *greet(const char *name) { return name && strcmp(name, "bob") == 0 ? "hi bob" : "hi"; }
void set_val(int32_t *out, int32_t v) { *out = v + 1; }
void reset_state(void) {}
"""


def main():
    tmp = tempfile.mkdtemp(prefix="bx_ffi_hdr_")
    hdr = os.path.join(tmp, "api.h")
    csrc = os.path.join(tmp, "api.c")
    lib = os.path.join(tmp, "libapi.so")
    with open(hdr, "w") as f:
        f.write(HDR)
    with open(csrc, "w") as f:
        f.write(C)
    cc = subprocess.run(["gcc", "-shared", "-fPIC", "-O2", "-o", lib, csrc],
                        capture_output=True, text=True)
    if cc.returncode != 0:
        print("  SKIP  fixture build failed: " + cc.stderr)
        return 1
    p = subprocess.run([sys.executable, TOOL, hdr, "--lib", lib],
                       capture_output=True, text=True)
    block = p.stdout
    check(p.returncode == 0 and 'foreign "' + lib + '": [' in block and
          'func add_i32(a: int32, b: int32) -> int32' in block and
          'func scale(x: float64, k: float32) -> float64' in block and
          'func greet(name: str) -> str' in block and
          'func set_val(out: out int32, v: int32) -> none' in block and
          'func reset_state() -> none' in block,
          "emits clean foreign block for supported prototypes", block + p.stderr)
    check("bad_complex" not in block and "skip_ptr" not in block and
          "skip_var" not in block and
          "skipped bad_complex" in p.stderr and
          "skipped skip_ptr" in p.stderr and
          "skipped skip_var" in p.stderr,
          "skips struct pointers, const numeric pointers and variadics honestly",
          p.stderr)

    # --only filter and --prefix
    p2 = subprocess.run([sys.executable, TOOL, hdr, "--lib", lib,
                         "--only", "add_i32,scale", "--prefix", "m_"],
                        capture_output=True, text=True)
    check(p2.returncode == 0 and "func m_add_i32(" in p2.stdout and
          "func m_scale(" in p2.stdout and "func m_greet(" not in p2.stdout,
          "--only and --prefix filter declarations", p2.stdout + p2.stderr)

    # End-to-end: run the generated block (without prefix)
    script = block + (
        'write("add=", add_i32(20, 22))\n'
        'write("scale=", scale(1.5, 2.0))\n'
        'write("greet=", greet("bob"), ",", greet("x"))\n'
        'letx v: 0\n'
        'set_val(&v, 41)\n'
        'write("v=", v)\n'
        'reset_state()\n'
        'write("done")\n'
    )
    path = os.path.join(tmp, "use.bx")
    with open(path, "w") as f:
        f.write(script)
    env = dict(os.environ)
    env["NO_COLOR"] = "1"
    for k in ("BLOOMX_NO_CACHE", "BLOOMX_CACHE_DIR"):
        env.pop(k, None)
    r = subprocess.run([BIN, "use.bx"], cwd=tmp, env=env,
                       capture_output=True, text=True, timeout=60)
    want = "add= 42\nscale= 3.0\ngreet= hi bob , hi\nv= 42\ndone\n"
    check(r.returncode == 0 and r.stdout == want,
          "generated block compiles and calls the C library",
          repr(r.stdout) + r.stderr)
    print("\n  Results: %d passed, %d failed" % (passes, fails))
    return 0 if fails == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
