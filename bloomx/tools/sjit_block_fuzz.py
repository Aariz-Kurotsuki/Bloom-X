#!/usr/bin/env python3
"""sjit_block_fuzz.py — differential fuzzer over Stage 6c top-level block sites.

Generates random top-level `if / elif / else` blocks (sometimes nested) over
str, int, list and map bindings using only the v1 supported subset: string
concatenation and str builtins, list.push / list.pop via guards, map
literal-key updates, int arithmetic, `if` conditions, and direct calls to
pure leaf functions.  `letx` is never emitted inside a branch (declined by
shape), and no loops are emitted (loops inside a top-level block are
declined by shape; the fuzzer targets the accepted block subset).

Every program runs on three engines — VM-only, JIT-only (BLOOMX_SJIT=0) and
JIT+SJIT (BLOOMX_SJIT=1) — and stdout, stderr (stats line stripped) and exit
status must be byte-identical.  The stats invariant must hold and the batch
must actually run compiled native blocks (a silent fallback to all-VM fails
the run).

Usage: tools/sjit_block_fuzz.py <bloomx> <vmonly> [count] [seed]
"""
import os
import random
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from sjit_harness import run_bin, split_stats, check_relation


def gen_stmts(rng, depth, map_kind, keys, use_helper):
    out = []
    for _ in range(rng.randint(1, 3)):
        r = rng.random()
        if r < 0.16:
            lit = rng.choice(['"x"', '"yz"', '""'])
            out.append('    %ss = s + %s' % ('    ' * depth, lit))
        elif r < 0.26:
            out.append('    %ss = str.upper(s)' % ('    ' * depth))
        elif r < 0.34 and use_helper:
            out.append('    %ss = s + wrap("k")' % ('    ' * depth))
        elif r < 0.42:
            lit = rng.choice(['"p"', '"q"', '"r"'])
            out.append('    %slist.push(xs, %s)' % ('    ' * depth, lit))
        elif r < 0.48:
            out.append('    %sif list.len(xs) |> 0: [' % ('    ' * depth))
            out.append('    %s    list.pop(xs)' % ('    ' * depth))
            out.append('    %s]' % ('    ' * depth))
        elif r < 0.58:
            k = rng.choice(keys)
            if map_kind == "int":
                out.append('    %sm["%s"] = m["%s"] + %s' %
                           ('    ' * depth, k, k, rng.choice(["1", "2", "3"])))
            else:
                out.append('    %sm["%s"] = m["%s"] + "%s"' %
                           ('    ' * depth, k, k, rng.choice(["u", "v"])))
        elif r < 0.68:
            out.append('    %si = i + %s' % ('    ' * depth, rng.choice(["1", "2"])))
        elif r < 0.80 and depth < 2:
            out.append('    %sif i == %d: [' % ('    ' * depth, rng.randint(0, 3)))
            out += gen_stmts(rng, depth + 1, map_kind, keys, use_helper)
            out.append('    %s] else: [' % ('    ' * depth))
            out += gen_stmts(rng, depth + 1, map_kind, keys, use_helper)
            out.append('    %s]' % ('    ' * depth))
        else:
            # direct assignment of a fresh int to another binding
            out.append('    %sn = n + 1' % ('    ' * depth))
    return out


def gen_program(rng):
    s0 = rng.choice(['""', '"a"', '"z"', '"ab"'])
    xs0 = rng.choice(["/[]", '/["q"]', '/["a", "b"]'])
    map_kind = rng.choice(["int", "str"])
    if map_kind == "int":
        m0 = rng.choice(['#{"a": 0}', '#{"a": 1, "b": 2}', '#{"a": 0, "b": 0, "c": 0}'])
        keys = ["a", "b", "c"]
        conds = ['m["a"] == 0', 'm["a"] |> 0', 'i == 0', 'i <| 2',
                 'str.len(s) == 1', 'list.len(xs) |> 0', 's == "a"']
    else:
        m0 = rng.choice(['#{"a": ""}', '#{"a": "x", "b": "y"}'])
        keys = ["a", "b"]
        conds = ['m["a"] == "x"', 'i == 0', 'i <| 2', 'str.len(s) == 1',
                 'list.len(xs) |> 0', 's == "a"', 's == "zz"']
    use_helper = rng.random() < 0.35
    L = []
    if use_helper:
        L += [
            'func wrap(s) -> str: [',
            '    <~ "[" + s + "]"',
            ']',
        ]
    L += [
        'letx i: %d' % rng.randint(0, 2),
        'letx s: %s' % s0,
        'letx xs: %s' % xs0,
        'letx m: %s' % m0,
        'letx n: 0',
    ]
    nbranch = rng.choice([1, 1, 2, 3])
    for bi in range(nbranch):
        kw = 'if' if bi == 0 else 'elif'
        L.append('%s %s: [' % (kw, rng.choice(conds)))
        L += gen_stmts(rng, 1, map_kind, keys, use_helper)
        L.append(']')
    if rng.random() < 0.6:
        L.append('else: [')
        L += gen_stmts(rng, 1, map_kind, keys, use_helper)
        L.append(']')
    L += [
        'write(s)',
        'write(i)',
        'write(n)',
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
        print("usage: sjit_block_fuzz.py <bloomx> <vmonly> [count] [seed]")
        return 2
    binary, vmonly = sys.argv[1], sys.argv[2]
    count = int(sys.argv[3]) if len(sys.argv) > 3 else 120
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
    print("sjit_block_fuzz: %d programs, %d mismatches, %d ran native, totals %r" %
          (count, bad, native_progs, tot))
    if bad == 0 and count > 0:
        if tot["native"] == 0:
            print("FAIL: no block program ran natively")
            return 1
        if tot["compiled"] == 0:
            print("FAIL: no block specialization compiled")
            return 1
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
