#!/usr/bin/env python3
"""sjit_builtins_p5_fuzz.py — differential fuzzer for Polish 5 builtins.

Generates random programs that a map accumulator loop forces onto the SJIT
loop site (the JIT declines map mutation), exercising the selective builtins
added in Polish 5:

  * `str.replace(s, old, new)`: multiple / overlapping / non-overlapping
    occurrences, empty `old`, empty `new`, UTF-8 text, no match, and results
    stored in a string-valued map accumulator or fed back into `s`;
  * `list.slice(lst, start, end)`: negative and out-of-range indices
    (clamping / empty slices), string and int element lists, chained slices,
    indexing a slice result, and replacing a local list with a slice;
  * a fraction of programs call the builtins with wrong argument types so
    the site declines statically and the VM raises the exact error.

Every program runs on three engines — VM-only, JIT-only (BLOOMX_SJIT=0) and
JIT+SJIT (BLOOMX_SJIT=1) — and stdout, stderr (stats line stripped) and exit
status must be byte-identical.  The stats invariant must hold and the batch
must actually execute compiled native loops (a silent all-VM fallback fails).

Usage: tools/sjit_builtins_p5_fuzz.py <bloomx> <vmonly> [count] [seed]
"""
import os
import random
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from sjit_harness import run_bin, split_stats, check_relation

S_BASE = ["banana", "aaaa", "abcabc", "x y x", "héllo héllo", "", "zz"]
S_OLD = ["a", "an", "ab", "aa", "é", "x y", "z", "q", "abc"]
S_NEW = ["", "A", "XY", "e", "..", "zz", "é"]


def gen_program(rng):
    s0 = rng.choice(S_BASE)
    xs0 = [rng.randint(-9, 9) for _ in range(rng.randint(1, 6))]
    n = rng.randint(1, 3)
    L = [
        'letx m: #{}',
        'letx mi: #{}',
        'letx s: "%s"' % s0,
        'letx xs: /[%s]' % ", ".join(str(v) for v in xs0),
        'letx i: 0',
        'cycle while i <| %d: [' % n,
    ]
    uid = 0
    for _ in range(rng.randint(2, 6)):
        uid += 1
        kind = rng.randint(0, 6)
        if kind == 0:
            old = rng.choice(S_OLD)
            new = rng.choice(S_NEW)
            L.append('    letx r%d: str.replace(s, "%s", "%s")' % (uid, old, new))
            L.append('    m["r"] = r%d' % uid)
        elif kind == 1:
            old = rng.choice(S_OLD)
            new = rng.choice(S_NEW)
            if old != "":
                L.append('    s = str.replace(s, "%s", "%s")' % (old, new))
            else:
                L.append('    letx e%d: str.replace(s, "", "%s")' % (uid, new))
                L.append('    m["r"] = e%d' % uid)
        elif kind == 2:
            a, b = rng.randint(-8, 8), rng.randint(-8, 8)
            L.append('    letx ys%d: list.slice(xs, %d, %d)' % (uid, a, b))
            L.append('    mi["n"] = list.len(ys%d)' % uid)
            L.append('    if list.len(ys%d) |> 0: [' % uid)
            L.append('        mi["v"] = ys%d[0]' % uid)
            L.append('    ] else: [')
            L.append('        mi["v"] = 0')
            L.append('    ]')
        elif kind == 3:
            a, b, c, d = (rng.randint(-8, 8) for _ in range(4))
            L.append('    letx cs%d: list.slice(list.slice(xs, %d, %d), %d, %d)'
                     % (uid, a, b, c, d))
            L.append('    mi["n"] = list.len(cs%d)' % uid)
        elif kind == 4:
            L.append('    xs = list.slice(xs, 0, list.len(xs))')
            L.append('    mi["n"] = list.len(xs)')
        elif kind == 5:
            old = rng.choice(S_OLD)
            new = rng.choice(S_NEW)
            L.append('    letx lit%d: str.replace("abababa", "%s", "%s")'
                     % (uid, old, new))
            L.append('    m["r"] = lit%d' % uid)
        else:
            a, b = rng.randint(-8, 8), rng.randint(-8, 8)
            L.append('    letx ls%d: list.slice(xs, %d, %d)' % (uid, a, b))
            L.append('    mi["n"] = list.len(ls%d)' % uid)
    L += [
        '    m["s"] = s',
        '    mi["n"] = list.len(xs)',
        '    i = i + 1',
        ']',
        'write(s)',
        'write(map.get(m, "s"))',
        'write(map.get(m, "r"))',
        'write(map.get(mi, "n"))',
        'write(map.get(mi, "v"))',
    ]
    return "\n".join(L) + "\n"


ERR_SNIPPETS = [
    '    m["v"] = str.replace("a", 1, "b")',
    '    m["v"] = str.replace(1, "a", "b")',
    '    m["v"] = str.replace("a", "b", 2.0)',
    '    m["v"] = list.slice("nope", 0, 1)',
    '    m["v"] = list.slice(xs, "0", 1)',
    '    m["v"] = list.slice(xs, 0, 1.5)',
    '    m["v"] = list.slice(5, 0, 1)',
]


def gen_error_program(rng):
    body = rng.choice(ERR_SNIPPETS)
    return ("letx m: #{}\n"
            "letx xs: /[1, 2]\n"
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
        print("usage: sjit_builtins_p5_fuzz.py <bloomx> <vmonly> [count] [seed]")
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
            if is_err and st.get("declined", 0) > 0:
                err_progs += 1
    print("sjit_builtins_p5_fuzz: %d programs, %d mismatches, %d ran native, "
          "%d declined error programs, totals %r" %
          (count, bad, native_progs, err_progs, tot))
    if bad == 0 and count > 0:
        if tot["native"] == 0:
            print("FAIL: no builtins program ran natively")
            return 1
        if tot["compiled"] == 0:
            print("FAIL: no builtins site compiled")
            return 1
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
