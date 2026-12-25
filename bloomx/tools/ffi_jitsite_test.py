#!/usr/bin/env python3
"""Stage 4.4 regression: JitSite FfiFunc retain/release lifecycle.

  * a loop calling a foreign function with a `handle` signature is declined
    by the loop JIT (VM fallback) and stays correct;
  * a foreign binding used in a natively compiled loop retains its FfiFunc
    across rebinding; releasing the old binding while new FfiFuncs are bound
    (allocator-reuse pressure) never reuses a freed FfiFunc under cached
    native code; output is exact for every round;
  * forcing loop-spec LRU eviction (>8 distinct loop variable type
    signatures at one loop site) releases retained FfiFuncs cleanly, and a
    later rebind still compiles/calls correctly;
  * the same stress runs under ASan/UBSan when a sanitizer binary is given.

Usage: ffi_jitsite_test.py ./bloomx [asan_bloomx]
"""
import os
import re
import subprocess
import sys
import tempfile

BIN = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else "./bloomx")
ASAN_BIN = os.path.abspath(sys.argv[2]) if len(sys.argv) > 2 else None
passes = 0
fails = 0
ROUNDS = 16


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


def parse_stats(out):
    m = re.search(r"^loop-jit: entries=(\d+) native=(\d+) errors=(\d+) "
                  r"fallback=(\d+) compiled=(\d+)", out, re.M)
    if not m:
        return None
    keys = ("entries", "native", "errors", "fallback", "compiled")
    return dict(zip(keys, (int(x) for x in m.groups())))


def main():
    tmp = tempfile.mkdtemp(prefix="bx_ffi_site_")
    csrc = os.path.join(tmp, "site.c")
    lib = os.path.join(tmp, "libsite.so")
    lines = ["#include <stdint.h>",
             "void *mk_handle(int x) { return (void *)(intptr_t)(x + 100); }",
             "int32_t use_handle(void *h) { return h ? (int32_t)(intptr_t)h : -1; }",
             "int32_t same_i32(int32_t x) { return x + 1; }"]
    for n in range(ROUNDS):
        lines.append("int32_t inc%d(int32_t x) { return x + %d; }" % (n, n))
    with open(csrc, "w") as f:
        f.write("\n".join(lines) + "\n")
    cc = subprocess.run(["gcc", "-shared", "-fPIC", "-O2", "-o", lib, csrc],
                        capture_output=True, text=True)
    if cc.returncode != 0:
        print("  SKIP  fixture build failed: " + cc.stderr.strip())
        return 1
    qlib = '"' + lib + '"'

    # ── 1. handle signatures decline the loop JIT ───────────────────────────
    script = (
        'foreign ' + qlib + ': [\n'
        '  func mk_handle(x: int32) -> handle\n'
        '  func use_handle(h: handle) -> int32\n'
        ']\n'
        'letx i: 0\n'
        'letx acc: 0\n'
        'cycle while i <| 5: [\n'
        '  letx h: mk_handle(i)\n'
        '  acc = acc + use_handle(h)\n'
        '  i = i + 1\n'
        ']\n'
        'write("acc=", acc)\n'
    )
    path = os.path.join(tmp, "decline.bx")
    with open(path, "w") as f:
        f.write(script)
    p = subprocess.run([BIN, "decline.bx"], cwd=tmp,
                       env=base_env({"BLOOMX_JIT_LOOP_STATS": "1"}),
                       capture_output=True, text=True, timeout=60)
    st = parse_stats(p.stdout + p.stderr)
    check(p.returncode == 0 and "acc= 510" in p.stdout and st is not None and
          st["compiled"] == 0 and st["entries"] >= 1 and st["errors"] == 0,
          "handle-return/arg foreign loop declines loop JIT and stays correct",
          p.stdout + p.stderr + str(st))

    # ── 2. rebind + allocator reuse under cached native loop code ───────────
    parts = []
    for n in range(ROUNDS):
        if n == 0:
            parts.append(
                'foreign ' + qlib + ': [\n  func inc0(x: int32) -> int32\n]\n'
                'letx r: inc0\n')
        else:
            parts.append(
                'inc%d = none\n' % (n - 1) +
                'foreign ' + qlib + ': [\n  func inc%d(x: int32) -> int32\n]\n' % n +
                'r = inc%d\n' % n)
        parts.append(
            'letx acc%d: 0\n' % n +
            'letx i%d: 0\n' % n +
            'cycle while i%d <| 5: [\n' % n +
            '  acc%d = acc%d + r(i%d)\n' % (n, n, n) +
            '  i%d = i%d + 1\n' % (n, n) +
            ']\n' +
            'write("r%d=", acc%d)\n' % (n, n))
    rebind_script = "".join(parts)
    # `inc%d = none` rebinds the BloomX variable to none; `r = incN` then
    # drops the previous FfiFunc while its native call site may still be
    # cached.  Correct results prove the site released/retained correctly.
    path = os.path.join(tmp, "rebind.bx")
    with open(path, "w") as f:
        f.write(rebind_script)
    p = subprocess.run([BIN, "rebind.bx"], cwd=tmp,
                       env=base_env({"BLOOMX_JIT_LOOP_STATS": "1"}),
                       capture_output=True, text=True, timeout=120)
    want = "".join("r%d= %d\n" % (n, 10 + 5 * n) for n in range(ROUNDS))
    st = parse_stats(p.stdout + p.stderr)
    check(p.returncode == 0 and p.stdout == want,
          "rebind under allocator reuse: every round calls the right symbol",
          repr(p.stdout) + p.stderr[:400])
    check(st is not None and st["compiled"] >= ROUNDS and st["errors"] == 0,
          "rebind recompiles native loop code after each new binding",
          str(st))

    # ── 3. LRU spec eviction at one loop site retaining FfiFunc ─────────────
    combos = []
    for a in ("1", "1.5", "true"):
        for b in ("2", "2.5", "false"):
            combos.append((a, b))
    lru = (
        'foreign ' + qlib + ': [\n'
        '  func same_i32(x: int32) -> int32\n'
        '  func inc3(x: int32) -> int32\n'
        ']\n'
        'letx r: same_i32\n'
        'func spin(a, b) -> int: [\n'
        '  letx acc: 0\n'
        '  letx i: 0\n'
        '  cycle while i <| 3: [\n'
        '    acc = acc + r(1)\n'
        '    a = a\n'
        '    b = b\n'
        '    i = i + 1\n'
        '  ]\n'
        '  <~ acc\n'
        ']\n'
    )
    for idx, (a, b) in enumerate(combos):
        lru += 'write("s%d=", spin(%s, %s))\n' % (idx, a, b)
    # After 9 distinct loop type signatures (> 8 specs) the oldest spec is
    # evicted; rebind and call again through the same loop site.
    lru += (
        'same_i32 = none\n'
        'r = inc3\n'
        'write("post=", spin(1, 2))\n'
        'write("done")\n'
    )
    path = os.path.join(tmp, "lru.bx")
    with open(path, "w") as f:
        f.write(lru)
    p = subprocess.run([BIN, "lru.bx"], cwd=tmp,
                       env=base_env({"BLOOMX_JIT_LOOP_STATS": "1"}),
                       capture_output=True, text=True, timeout=120)
    want_lru = "".join("s%d= %d\n" % (i, (1 + 1) * 3) for i in range(len(combos)))
    # same_i32(1)=2 -> 6; inc3(1)=4 -> 12
    want_lru += "post= 12\ndone\n"
    check(p.returncode == 0 and p.stdout == want_lru,
          "LRU spec eviction (>8 signatures at one loop) releases FfiFunc cleanly",
          repr(p.stdout) + p.stderr[:400])

    # ── 4. ASan/UBSan over the stress scripts ───────────────────────────────
    if ASAN_BIN and os.path.exists(ASAN_BIN):
        env = base_env({"ASAN_OPTIONS": "detect_leaks=1:abort_on_error=1",
                        "UBSAN_OPTIONS": "print_stacktrace=1:halt_on_error=1"})
        p1 = subprocess.run([ASAN_BIN, "rebind.bx"], cwd=tmp, env=env,
                            capture_output=True, text=True, timeout=180)
        p2 = subprocess.run([ASAN_BIN, "lru.bx"], cwd=tmp, env=env,
                            capture_output=True, text=True, timeout=180)
        bad = any(("ERROR: AddressSanitizer" in r.stderr or
                   "runtime error:" in r.stderr or
                   "LeakSanitizer" in r.stderr) for r in (p1, p2))
        check(p1.returncode == 0 and p1.stdout == want and
              p2.returncode == 0 and p2.stdout == want_lru and not bad,
              "ASan/UBSan: FfiFunc retain/release and LRU eviction leak-free",
              p1.stdout[:200] + p1.stderr[:300] + p2.stderr[:300])

    print("\n  Results: %d passed, %d failed" % (passes, fails))
    return 0 if fails == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
