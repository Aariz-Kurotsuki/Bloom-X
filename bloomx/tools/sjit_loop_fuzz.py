#!/usr/bin/env python3
"""sjit_loop_fuzz.py — differential fuzzer over Stage 6b whole-loop sites.

Generates random `cycle while i <| N` loops over str, int, list and map
bindings using only the v1 supported subset: int counter arithmetic
(+/-), string concatenation, list.push, map literal-key updates inside
if/else or bare if blocks, `letx` locals in the body, guarded break/continue,
and direct calls to pure leaf functions.  Bodies always increment `i` first,
so every program terminates.  A program-wide style bit makes roughly a
quarter of programs use self-concat (`s = s + R`) string assignments, which
Stage 6d declines to the VM; the rest use non-self concat
(`s = str.upper(s) + R`) so native loop coverage stays broad.

Every program runs on three engines — VM-only, JIT-only (BLOOMX_SJIT=0) and
JIT+SJIT (BLOOMX_SJIT=1) — and stdout, stderr (stats line stripped) and exit
status must be byte-identical.  The stats invariant must hold and the batch
must actually execute compiled native loops (a silent fallback to all-VM
fails the run).

Usage: tools/sjit_loop_fuzz.py <bloomx> <vmonly> [count] [seed]
"""
import os
import random
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from sjit_harness import run_bin, split_stats, check_relation


def gen_program(rng):
    n = rng.randint(1, 7)
    start_i = rng.choice([0, 0, 0, 1, 2])
    s0 = rng.choice(['""', '"a"', '"z"'])
    xs0 = rng.choice(["/[]", '/["q"]', '/["a", "b"]'])
    map_kind = rng.choice(["int", "str"])
    if map_kind == "int":
        m0 = rng.choice(['#{"a": 0}', '#{"a": 1, "b": 2}', '#{"a": 0, "b": 0, "c": 0}'])
        ma, mb = "0", "1"
    else:
        m0 = rng.choice(['#{"a": ""}', '#{"a": "x", "b": "y"}'])
        ma, mb = '"a"', '"b"'

    use_helper = rng.random() < 0.35
    self_concat = rng.random() < 0.25

    def cat(rhs, self_form=None):
        # self_form: explicit `s = <expr using s as a bare + leaf>` when
        # requested; default is `s = s + rhs`.  Non-self uses str.upper(s)
        # so the + spine has no bare `s` leaf and Stage 6d stays native.
        if self_concat:
            return self_form if self_form is not None else ('s = s + %s' % rhs)
        return 's = str.upper(s) + %s' % rhs

    L = []
    if use_helper:
        L += [
            'func wrap(s) -> str: [',
            '    <~ "[" + s + "]"',
            ']',
        ]
    L += [
        'letx i: %d' % start_i,
        'letx s: %s' % s0,
        'letx xs: %s' % xs0,
        'letx m: %s' % m0,
        'cycle while i <| %d: [' % n,
        '    i = i + 1',
    ]
    nstmts = rng.randint(1, 4)
    keys = ["a", "b", "c"] if map_kind == "int" else ["a", "b"]
    for _ in range(nstmts):
        r = rng.random()
        if r < 0.14:
            lit = rng.choice(['"x"', '"yz"', '""'])
            L.append('    ' + cat(lit))
        elif r < 0.24 and use_helper:
            if self_concat:
                L.append('    s = s + wrap("k")')
            else:
                L.append('    s = wrap("k") + str.upper(s)')
        elif r < 0.34:
            L.append('    letx t: "t"')
            L.append('    ' + cat('t'))
        elif r < 0.44:
            lit = rng.choice(['"p"', '"q"', '"r"'])
            L.append('    list.push(xs, %s)' % lit)
        elif r < 0.56:
            k = rng.choice(keys)
            L.append('    if i == %d: [' % rng.randint(1, n + 1))
            if map_kind == "int":
                L.append('        m["%s"] = m["%s"] + %s' % (k, k, rng.choice(["1", "2"])))
            else:
                L.append('        m["%s"] = m["%s"] + "u"' % (k, k))
            L.append('    ]')
        elif r < 0.68:
            k = rng.choice(keys)
            L.append('    if i == %d: [' % rng.randint(1, n + 1))
            L.append('        ' + cat('"a"'))
            L.append('        list.push(xs, "e")')
            L.append('    ] else: [')
            if map_kind == "int":
                L.append('        m["%s"] = m["%s"] + 3' % (k, k))
            else:
                L.append('        m["%s"] = m["%s"] + "e"' % (k, k))
            L.append('        ' + cat('"b"'))
            L.append('    ]')
        elif r < 0.76:
            L.append('    if i == %d: [ continue ]' % rng.randint(1, n + 1))
            L.append('    ' + cat('"c"'))
        elif r < 0.83:
            L.append('    if i == %d: [ break ]' % rng.randint(1, n + 1))
            L.append('    ' + cat('"d"'))
        elif r < 0.90:
            L.append('    letx k: str.upper("m")')
            L.append('    ' + cat('k'))
        else:
            L.append('    if i |> 1: [')
            L.append('        ' + cat('"g"'))
            L.append('    ]')
    L += [
        ']',
        'write(s)',
        'write(i)',
        'write(str.join(xs, ","))',
        'write(str.join(map.keys(m), ","))',
        'write(str.join(map.vals(m), ","))',
    ]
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
        print("usage: sjit_loop_fuzz.py <bloomx> <vmonly> [count] [seed]")
        return 2
    binary, vmonly = sys.argv[1], sys.argv[2]
    count = int(sys.argv[3]) if len(sys.argv) > 3 else 150
    seed = int(sys.argv[4]) if len(sys.argv) > 4 else 1
    rng = random.Random(seed)
    bad = 0
    tot = dict(entries=0, native=0, deopt=0, errors=0, declined=0, compiled=0)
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
    print("sjit_loop_fuzz: %d programs, %d mismatches, %d ran native, totals %r" %
          (count, bad, native_progs, tot))
    if bad == 0 and count > 0:
        if tot["native"] == 0:
            print("FAIL: no loop program ran natively")
            return 1
        if tot["compiled"] == 0:
            print("FAIL: no loop specialization compiled")
            return 1
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
