#!/usr/bin/env python3
"""sjit_list_fuzz.py — differential fuzzer over Stage 3 list functions.

Generates random functions with a `str` parameter (so the JIT declines and
SJIT gets the call) that build homogeneous int/float/str lists from literals,
`str.split` or `/[]` + pushes, optionally alias them, and apply random
push / index write / pop / index read / sort / first / last / if-branch
mutations, tracing the list state after each step.  Some programs poke
out-of-range / empty-list errors (caught or uncaught).

Every program is run on three engines — VM-only, JIT-only (BLOOMX_SJIT=0)
and JIT+SJIT (BLOOMX_SJIT=1) — and stdout, stderr (stats line stripped) and
exit status must be byte-identical across all three.  The stats invariant
must hold, and the batch must actually execute compiled native calls (so a
silent regression to all-VM is caught).

Usage: tools/sjit_list_fuzz.py <bloomx> <vmonly> [count] [seed]
"""
import os
import random
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from sjit_harness import run_bin, split_stats, check_relation

STRS = ['"a"', '"bb"', '"ccc"', '""', '"x,y"', '"hello"', '"Z"', '"a,b,c"']
INTS = ["0", "1", "2", "3", "-1", "7", "10"]
FLOATS = ["0.5", "-1.25", "2.0", "3.5", "-0.5"]
SEPS = ['","', '":"', '" "']
JOIN_SEPS = ['","', '":"', '"|"', '"-"', '""']


def gen_program(rng):
    T = rng.choice(["int", "float", "str"])
    if T == "int":
        vals = [rng.choice(INTS) for _ in range(6)]
    elif T == "float":
        vals = [rng.choice(FLOATS) for _ in range(6)]
    else:
        vals = [rng.choice(STRS) for _ in range(6)]
    jsep = rng.choice(JOIN_SEPS)
    val = lambda: rng.choice(vals)

    def lit_list(n):
        return "/[" + ", ".join(val() for _ in range(n)) + "]"

    L = []
    L.append('func f(s, i) -> str: [')
    L.append('    letx out: ""')
    vars_ = []
    tmpn = [0]
    # Initial list
    init_kind = rng.randrange(3 if T == "str" else 2)
    if init_kind == 0:
        L.append('    letx a: ' + lit_list(rng.randint(2, 4)))
    elif init_kind == 1:
        L.append('    letx a: /[]')
        for _ in range(rng.randint(1, 3)):
            L.append('    list.push(a, %s)' % val())
    else:
        L.append('    letx a: str.split(s, %s)' % rng.choice(SEPS))
    vars_.append("a")
    if rng.random() < 0.55:
        L.append('    letx b: a')
        vars_.append("b")
    if rng.random() < 0.25:
        L.append('    letx c: %s' % (rng.choice(vars_)))
        vars_.append("c")

    def trace(extra=None):
        parts = ['str.join(%s, %s)' % (v, jsep) for v in vars_]
        for e in (extra or []):
            parts.append(e)
        L.append('    out = out + ' + ' + "|" + '.join(parts) + ' + "\\n"')

    def elem_str(expr):
        return expr if T == "str" else 'str.from(%s)' % expr

    for _ in range(rng.randint(3, 7)):
        step = rng.randrange(12)
        v = rng.choice(vars_)
        if step in (0, 1, 2):  # push
            L.append('    list.push(%s, %s)' % (v, val()))
            trace()
        elif step in (3, 4):  # index write
            idx = rng.choice(["0", "-1", "1", "2", "9"])
            L.append('    %s[%s] = %s' % (v, idx, val()))
            trace()
        elif step == 5:  # pop
            p = "p%d" % tmpn[0]
            tmpn[0] += 1
            L.append('    letx %s: list.pop(%s)' % (p, v))
            trace([elem_str(p)])
        elif step == 6:  # index read
            r = "r%d" % tmpn[0]
            tmpn[0] += 1
            idx = rng.choice(["0", "-1", "1", "2", "9"])
            L.append('    letx %s: %s[%s]' % (r, v, idx))
            trace([elem_str(r)])
        elif step == 7:  # sort
            L.append('    list.sort(%s)' % v)
            trace()
        elif step == 8:  # first / last
            q = "q%d" % tmpn[0]
            tmpn[0] += 1
            fn = rng.choice(["list.first", "list.last"])
            L.append('    letx %s: %s(%s)' % (q, fn, v))
            trace([elem_str(q)])
        elif step == 9 and len(vars_) < 3:  # alias
            nv = "d%d" % len(vars_)
            L.append('    letx %s: %s' % (nv, v))
            vars_.append(nv)
            trace()
        elif step == 10:  # reassign fresh literal
            L.append('    %s = %s' % (v, lit_list(rng.randint(1, 3))))
            trace()
        else:  # if/else with mutations
            cond = rng.choice(['str.len(s) |> 1', 'str.len(s) |> 2',
                               'str.has(s, "a")', 's == "a"'])
            L.append('    if %s: [' % cond)
            op = rng.randrange(3)
            if op == 0:
                L.append('        list.push(%s, %s)' % (v, val()))
            elif op == 1:
                L.append('        list.sort(%s)' % v)
            else:
                L.append('        %s[0] = %s' % (v, val()))
            L.append('    ] else: [')
            op2 = rng.randrange(3)
            if op2 == 0:
                L.append('        list.push(%s, %s)' % (v, val()))
            elif op2 == 1:
                L.append('        list.sort(%s)' % v)
            else:
                L.append('        %s[-1] = %s' % (v, val()))
            L.append('    ]')
            trace()

    L.append('    <~ out')
    L.append(']')
    # Top-level calls
    sarg = rng.choice(STRS)
    iarg = rng.choice(INTS)
    call = 'f(%s, %s)' % (sarg, iarg)
    if rng.random() < 0.35:
        L.append('try: [ write(%s) ] catch e: [ write("c:" + str.from(e)) ]' % call)
    else:
        L.append('write(%s)' % call)
    if rng.random() < 0.4:
        L.append('write(f(%s, %s))' % (rng.choice(STRS), rng.choice(INTS)))
    return "\n".join(L) + "\n"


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
        print("usage: sjit_list_fuzz.py <bloomx> <vmonly> [count] [seed]")
        return 2
    binary, vmonly = sys.argv[1], sys.argv[2]
    count = int(sys.argv[3]) if len(sys.argv) > 3 else 200
    seed = int(sys.argv[4]) if len(sys.argv) > 4 else 1
    rng = random.Random(seed)
    bad = 0
    tot = dict(entries=0, native=0, deopt=0, errors=0, declined=0,
               compiled=0)
    native_progs = 0
    for i in range(count):
        src = gen_program(rng)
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
    print("sjit_list_fuzz: %d programs, %d mismatches, %d ran native, "
          "totals %r" % (count, bad, native_progs, tot))
    if bad == 0 and count > 0:
        if tot["native"] == 0:
            print("FAIL: no list program ran natively")
            return 1
        if tot["compiled"] == 0:
            print("FAIL: no list specialization compiled")
            return 1
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
