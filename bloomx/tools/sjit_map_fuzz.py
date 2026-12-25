#!/usr/bin/env python3
"""sjit_map_fuzz.py — differential fuzzer over Stage 4 map functions.

Generates random functions with a `str` parameter (so the JIT declines and
SJIT gets the call) that build homogeneous int/float/str/bool maps from
literals or `#{}` + literal-key writes, optionally duplicate keys, alias
them, and apply random writes / deletes (mostly literal keys, occasionally
the non-literal `s` parameter) / reads / map.get / map.has / map.len / len /
map.keys / map.vals, with if-branches writing the same key on both sides.
Traces map keys, selected reads and length after each step.

Reads mostly target keys that are definitely present so a healthy share of
programs compile natively, while a minority read unproven keys or use
non-literal keys to exercise the decline -> VM paths.  Every program is run
on three engines — VM-only, JIT-only (BLOOMX_SJIT=0) and JIT+SJIT
(BLOOMX_SJIT=1) — and stdout, stderr (stats line stripped) and exit status
must be byte-identical across all three.  The stats invariant must hold, and
the batch must actually execute compiled native calls (so a silent
regression to all-VM is caught).

Usage: tools/sjit_map_fuzz.py <bloomx> <vmonly> [count] [seed]
"""
import os
import random
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from sjit_harness import run_bin, split_stats, check_relation

STRS = ['"a"', '"bb"', '"ccc"', '""', '"xy"', '"hello"', '"Z"']
INTS = ["0", "1", "2", "3", "-1", "7", "10"]
FLOATS = ["0.5", "-1.25", "2.0", "3.5", "-0.5"]
BOOLS = ["true", "false"]
KEYS = ["a", "b", "c", "d", "e", "f"]
JOIN_SEPS = ['","', '":"', '"|"', '"-"', '""']


def gen_program(rng):
    T = rng.choice(["int", "float", "str", "bool"])
    if T == "int":
        vals = [rng.choice(INTS) for _ in range(8)]
    elif T == "float":
        vals = [rng.choice(FLOATS) for _ in range(8)]
    elif T == "bool":
        vals = [rng.choice(BOOLS) for _ in range(8)]
    else:
        vals = [rng.choice(STRS) for _ in range(8)]
    jsep = rng.choice(JOIN_SEPS)
    val = lambda: rng.choice(vals)
    keypool = rng.sample(KEYS, rng.randint(2, 4))

    def lit_map(keys):
        return "#{" + ", ".join('"%s": %s' % (k, val()) for k in keys) + "}"

    def read_expr(v, k):
        if rng.random() < 0.5:
            e = 'map.get(%s, "%s")' % (v, k)
        else:
            e = '%s["%s"]' % (v, k)
        return e if T == "str" else 'str.from(%s)' % e

    L = ['func f(s, i) -> str: [', '    letx out: ""']
    vars_ = []
    varkeys = {}   # tracked vars -> set of definite literal keys, None = untracked
    init_kind = rng.randrange(4)
    if init_kind in (0, 1):
        ks = list(keypool)
        if init_kind == 1:
            ks = ks + [rng.choice(ks)]  # duplicate key literal
        L.append('    letx a: ' + lit_map(ks))
        keys_a = set(keypool)
    elif init_kind == 2:
        L.append('    letx a: #{}')
        keys_a = set()
        for k in keypool[:rng.randint(1, len(keypool))]:
            L.append('    a["%s"] = %s' % (k, val()))
            keys_a.add(k)
    else:
        L.append('    letx a: #{}')
        k0 = keypool[0]
        L.append('    a["%s"] = %s' % (k0, val()))
        L.append('    a["%s"] = %s' % (k0, val()))
        keys_a = {k0}
    vars_.append("a")
    varkeys["a"] = set(keys_a)
    if rng.random() < 0.55:
        L.append('    letx b: a')
        vars_.append("b")
        varkeys["b"] = set(varkeys["a"])
    if rng.random() < 0.25:
        src = rng.choice(vars_)
        L.append('    letx c: %s' % src)
        vars_.append("c")
        varkeys["c"] = None if varkeys[src] is None else set(varkeys[src])

    reads = []
    allow_s = rng.random() < 0.15   # rare non-literal key use -> decline path

    def trace():
        parts = ['str.join(map.keys(%s), %s)' % (v, jsep) for v in vars_]
        parts.append('str.from(map.len(a))')
        parts += reads[-2:]
        L.append('    out = out + ' + ' + "|" + '.join(parts) + ' + "\\n"')

    for _ in range(rng.randint(3, 7)):
        v = rng.choice(vars_)
        op = rng.randrange(10)
        if op in (0, 1):  # literal-key write (sometimes a new key)
            if varkeys[v] and rng.random() < 0.7:
                k = rng.choice(sorted(varkeys[v]))
            else:
                k = rng.choice(KEYS)
            L.append('    %s["%s"] = %s' % (v, k, val()))
            if varkeys[v] is not None:
                varkeys[v].add(k)
            if rng.random() < 0.45:
                reads.append(read_expr(v, k))
        elif op == 2:  # delete literal key (may be missing)
            k = rng.choice(KEYS)
            L.append('    map.del(%s, "%s")' % (v, k))
            if varkeys[v] is not None:
                varkeys[v].discard(k)
        elif op in (3, 4) and allow_s:  # non-literal key ops via s
            if op == 3:
                L.append('    %s[s] = %s' % (v, val()))
                if rng.random() < 0.5:
                    reads.append('str.from(%s[s])' % v)
            else:
                L.append('    map.del(%s, s)' % v)
            varkeys[v] = None
        elif op == 5:  # read / map.get: mostly a proven key, sometimes not
            keys = sorted(varkeys[v]) if varkeys.get(v) else []
            if keys and rng.random() < 0.8:
                k = rng.choice(keys)
            else:
                k = rng.choice(KEYS)
            reads.append(read_expr(v, k))
        elif op == 6:  # map.has
            k = rng.choice(KEYS)
            reads.append('str.from(map.has(%s, "%s"))' % (v, k))
        elif op == 7:  # map.vals / keys
            if T == "str":
                reads.append('str.join(map.vals(%s), %s)' % (v, jsep))
            else:
                reads.append('str.from(len(map.vals(%s)))' % v)
        elif op == 8:  # len / map.len
            reads.append('str.from(map.len(%s))' % v)
            reads.append('str.from(len(%s))' % v)
        else:  # if-branch writing the same literal key on both sides
            k = rng.choice(KEYS)
            cond = 'i |> 0' if rng.random() < 0.5 else 'i <| 0'
            L.append('    if %s: [' % cond)
            L.append('        %s["%s"] = %s' % (v, k, val()))
            L.append('    ] else: [')
            L.append('        %s["%s"] = %s' % (v, k, val()))
            L.append('    ]')
            if varkeys[v] is not None:
                varkeys[v].add(k)
            reads.append(read_expr(v, k))
        trace()
    L.append('    <~ out')
    L.append(']')
    call = 'f(%s, %s)' % (rng.choice(STRS), rng.choice(INTS))
    if rng.random() < 0.3:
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
        print("usage: sjit_map_fuzz.py <bloomx> <vmonly> [count] [seed]")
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
    print("sjit_map_fuzz: %d programs, %d mismatches, %d ran native, "
          "totals %r" % (count, bad, native_progs, tot))
    if bad == 0 and count > 0:
        if tot["native"] == 0:
            print("FAIL: no map program ran natively")
            return 1
        if tot["compiled"] == 0:
            print("FAIL: no map specialization compiled")
            return 1
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
