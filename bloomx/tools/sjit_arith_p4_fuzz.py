#!/usr/bin/env python3
"""sjit_arith_p4_fuzz.py — differential fuzzer for Polish 4 arithmetic.

Generates random programs that a map accumulator loop forces onto the SJIT
loop site (the JIT declines map mutation), exercising:

  * Finding 4: int `+ - * / %`, unary `-`, float and mixed int/float
    arithmetic, float/float and mixed comparisons, and runtime errors
    (add/sub/mul/div/mod overflow, division/modulo by zero, unary-neg
    overflow, float division by zero) with exact VM messages and line:col;
  * Finding 5: empty-map accumulator loops, plus maps that start with a
    pre-existing key and grow inside the loop (subset key guard);
  * Finding 6: `letx` locals declared inside both if/else branches.

A fraction of programs deliberately end in a runtime arithmetic error to
cover the native error paths.  Every program runs on three engines — VM-only,
JIT-only (BLOOMX_SJIT=0) and JIT+SJIT (BLOOMX_SJIT=1) — and stdout, stderr
(stats line stripped) and exit status must be byte-identical.  The stats
invariant must hold and the batch must actually execute compiled native
loops (a silent all-VM fallback fails).

Usage: tools/sjit_arith_p4_fuzz.py <bloomx> <vmonly> [count] [seed]
"""
import os
import random
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from sjit_harness import run_bin, split_stats, check_relation


def int_expr(rng, depth=0):
    if depth >= 1 or rng.random() < 0.35:
        return rng.choice(["i", str(rng.randint(1, 9)), "acc"])
    op = rng.choice(["+", "-", "*", "/", "%", "neg"])
    if op == "neg":
        return "-(%s)" % int_expr(rng, depth + 1)
    if op in ("+", "-"):
        return "(%s %s %s)" % (int_expr(rng, depth + 1), op,
                               int_expr(rng, depth + 1))
    atom = rng.choice(["i", "acc", str(rng.randint(1, 9))])
    if op == "*":
        return "(%s * %s)" % (atom, rng.choice(["(i + 2)", str(rng.randint(1, 5))]))
    if op == "/":
        return "(%s / %s)" % (atom, rng.choice(["2", "3", "4", "5", "(i + 3)"]))
    return "(%s %% %s)" % (atom, rng.choice(["2", "3", "4", "5"]))


def float_expr(rng):
    r = rng.random()
    if r < 0.30:
        return rng.choice(["f", "0.5", "1.25", "3.5"])
    if r < 0.55:
        return "(%s %s %s)" % (
            rng.choice(["f", "(f * 2.0)", "(f + 0.25)"]),
            rng.choice(["+", "-", "*"]),
            rng.choice(["0.5", "1.5", "2.0", "i", "(i - 1)"]))
    if r < 0.80:
        return "(%s / %s)" % (
            rng.choice(["(f * 2.0 + i)", "(f + 1.5)", "(i + 1)"]),
            rng.choice(["2.0", "4.0", "3.5", "8.0"]))
    return "(%s * 0.75)" % rng.choice(["f", "(f + i)", "(i + 0.5)"])


def gen_program(rng):
    pre = rng.random() < 0.3
    n = rng.randint(1, 5)
    L = [
        'letx m: #{ "seed": 7 }' if pre else 'letx m: #{}',
        'letx acc: %d' % rng.randint(0, 4),
        'letx f: 0.25',
        'letx i: 0',
        'cycle while i <| %d: [' % n,
        '    m["v"] = acc',
    ]
    if pre:
        L.append('    m["seed"] = (map.get(m, "seed") + i) % 1000')
    uid = 0
    for _ in range(rng.randint(2, 5)):
        uid += 1
        kind = rng.randint(0, 6)
        t = "t%d" % uid
        if kind == 0:
            L.append("    acc = acc + %s" % int_expr(rng))
        elif kind == 1:
            L.append("    letx %s: %s" % (t, int_expr(rng)))
            L.append("    acc = acc + %s" % t)
        elif kind == 2:
            L.append("    f = %s" % float_expr(rng))
        elif kind == 3:
            a, b = "a%d" % uid, "b%d" % uid
            op = rng.choice(["<|", "|>", "<=", ">=", "==", "!="])
            L.append("    letx %s: %s" % (a, int_expr(rng)))
            L.append("    letx %s: %s" % (b, float_expr(rng)))
            L.append('    if %s %s %s: [ m["c"] = 1 ] else: [ m["c"] = 0 ]'
                     % (a, op, b))
        elif kind == 4:
            cond = "%s %s %s" % (
                int_expr(rng),
                rng.choice(["<|", "|>", "<=", ">="]),
                rng.choice(["2.5", "3.5", "(f + 1.0)"]))
            u, w, x = "u%d" % uid, "w%d" % uid, "x%d" % uid
            L.append("    if %s: [" % cond)
            L.append("        letx %s: %s" % (u, int_expr(rng)))
            L.append('        m["v"] = %s + acc' % u)
            L.append("    ] else: [")
            L.append("        letx %s: %s" % (w, int_expr(rng)))
            L.append("        letx %s: %s * 2" % (x, w))
            L.append('        m["v"] = %s + acc' % x)
            L.append("    ]")
        elif kind == 5:
            q = "q%d" % uid
            L.append("    letx %s: %s" % (q, float_expr(rng)))
            L.append("    f = %s - 0.125" % q)
        else:
            L.append('    m["v"] = %s' % int_expr(rng))
            L.append('    m["c"] = %s' % rng.choice(["1", "0", "i"]))
    L += [
        '    if f <| 2.0: [ m["c"] = 1 ] else: [ m["c"] = 0 ]',
        '    i = i + 1',
        ']',
        'write(acc)',
        'write(f)',
        'write(map.get(m, "v"))',
        'write(map.get(m, "c"))',
    ]
    if pre:
        L.append('write(map.get(m, "seed"))')
    return "\n".join(L) + "\n"


ERR_SNIPPETS = [
    '    letx ei: 9223372036854775807\n'
    '    letx ey: ei + 1\n'
    '    m["v"] = ey',
    '    letx ei: -9223372036854775807\n'
    '    letx ey: ei - 2\n'
    '    m["v"] = ey',
    '    letx ei: 4611686018427387904\n'
    '    letx ey: ei * 4\n'
    '    m["v"] = ey',
    '    letx ei: -9223372036854775807 - 1\n'
    '    letx ey: -ei\n'
    '    m["v"] = ey',
    '    letx ei: 1\n'
    '    letx ed: 0\n'
    '    letx ey: ei / ed\n'
    '    m["v"] = ey',
    '    letx ei: -9223372036854775807 - 1\n'
    '    letx ed: 0 - 1\n'
    '    letx ey: ei / ed\n'
    '    m["v"] = ey',
    '    letx ei: 1\n'
    '    letx ed: 0\n'
    '    letx ey: ei % ed\n'
    '    m["v"] = ey',
    '    letx ei: -9223372036854775807 - 1\n'
    '    letx ed: 0 - 1\n'
    '    letx ey: ei % ed\n'
    '    m["v"] = ey',
    '    letx ey: 5.0 / 0.0\n'
    '    m["v"] = ey',
]


def gen_error_program(rng):
    body = rng.choice(ERR_SNIPPETS)
    return ("letx m: #{}\n"
            "letx i: 1\n"
            "cycle while i |> 0: [\n"
            "%s\n"
            "    i = 0\n"
            "]\n" % body)


def one(binary, vmonly, src):
    with tempfile.NamedTemporaryFile("w", suffix=".bx", delete=False) as f:
        f.write(src)
        path = f.name
    try:
        vm = run_bin(vmonly, path, timeout=20)
        jit = run_bin(binary, path, {"BLOOMX_SJIT": "0",
                                     "BLOOMX_SJIT_STATS": "1"}, timeout=20)
        sj = run_bin(binary, path, {"BLOOMX_SJIT": "1",
                                    "BLOOMX_SJIT_STATS": "1"}, timeout=20)
        jst, jerr = split_stats(jit[2])
        sst, serr = split_stats(sj[2])
    finally:
        os.unlink(path)
    det = []
    if vm[0] != jit[0] or vm[0] != sj[0]:
        det.append("rc vm=%r jit=%r sjit=%r" % (vm[0], jit[0], sj[0]))
    if not (vm[1] == jit[1] == sj[1]):
        det.append("stdout differs:\n--vm\n%s\n--jit\n%s\n--sjit\n%s" %
                   (vm[1].decode("utf-8", "replace"),
                    jit[1].decode("utf-8", "replace"),
                    sj[1].decode("utf-8", "replace")))
    if not (vm[2] == jerr == serr):
        det.append("stderr differs:\n--vm\n%s\n--jit\n%s\n--sjit\n%s" %
                   (vm[2].decode("utf-8", "replace"),
                    jerr.decode("utf-8", "replace"),
                    serr.decode("utf-8", "replace")))
    if not check_relation(jst) or not check_relation(sst):
        det.append("stats relation broken: jit=%r sjit=%r" % (jst, sst))
    return det, sst


def main():
    if len(sys.argv) < 3:
        print("usage: sjit_arith_p4_fuzz.py <bloomx> <vmonly> [count] [seed]")
        return 2
    binary, vmonly = sys.argv[1], sys.argv[2]
    count = int(sys.argv[3]) if len(sys.argv) > 3 else 80
    seed = int(sys.argv[4]) if len(sys.argv) > 4 else 1
    rng = random.Random(seed)
    bad = 0
    tot = dict(entries=0, native=0, deopt=0, errors=0, declined=0, compiled=0)
    native_progs = 0
    err_progs = 0
    for i in range(count):
        if rng.random() < 0.15:
            src = gen_error_program(rng)
            is_err = True
        else:
            src = gen_program(rng)
            is_err = False
        det, st = one(binary, vmonly, src)
        if det:
            bad += 1
            print("FAIL case %d:\n%s\n--- source ---\n%s" %
                  (i, "\n".join(det), src))
            if bad >= 5:
                break
        if st:
            for k in tot:
                tot[k] += st.get(k, 0)
            if st.get("native", 0) > 0:
                native_progs += 1
            if is_err and st.get("errors", 0) > 0:
                err_progs += 1
    print("sjit_arith_p4_fuzz: %d programs, %d mismatches, %d ran native, "
          "%d hit native errors, totals %r" %
          (count, bad, native_progs, err_progs, tot))
    if bad == 0 and count > 0:
        if tot["native"] == 0:
            print("FAIL: no arithmetic program ran natively")
            return 1
        if tot["compiled"] == 0:
            print("FAIL: no arithmetic site compiled")
            return 1
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
