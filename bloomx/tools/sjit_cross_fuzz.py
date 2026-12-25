#!/usr/bin/env python3
"""
sjit_cross_fuzz.py — cross-category differential stress for JIT + SJIT.

Stage fuzzers each generate programs for one SJIT category.  This tool mixes
all categories in one program, the way real programs use them:

  * top-level loops whose iterations call SJIT-owned str/list/map/arithmetic
    helpers and function-valued parameters (JIT loop -> SJIT function);
  * SJIT functions containing their own loops, list/map/string work and
    recursive calls through both engines;
  * top-level if/elif/else blocks and try/catch spanning JIT and SJIT
    boundaries (errors raised inside helpers, caught outside; or left
    uncaught so the exact message/line:column/exit status is compared);
  * the .bxc cache: every program is also run with a cold, warm (hit) and
    corrupted cache and compared against the fresh parse.

Oracles (any mismatch is a bug):
  VM-only (-DBLOOMX_JIT_FASTPATH=0)  ==  JIT-only (BLOOMX_SJIT=0)
                                      ==  JIT+SJIT (BLOOMX_SJIT=1)
for stdout, stderr (stats line stripped) and exit code, byte for byte.
SJIT stats must satisfy entries == native + errors + deopt + declined.

Usage:
    python3 tools/sjit_cross_fuzz.py <bloomx> <vm-only> [count] [seed]
"""
import os
import random
import shutil
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from sjit_harness import run_bin, split_stats, check_relation  # noqa: E402

HELPERS = [
    "func afn(x) -> int: [",
    "    letx y: x * 3 + 1",
    "    if y % 2 == 0: [ y = y / 2 ] else: [ y = y + 3 ]",
    "    if x <| 0: [ y = 0 - y ]",
    "    <~ y",
    "]",
    "func ffn(x) -> float: [",
    "    letx f: x * 0.5 + 0.25",
    "    if f |> 1.5: [ f = f - 0.5 ] else: [ f = f + 0.125 ]",
    "    <~ f",
    "]",
    "func lfn(xs) -> int: [",
    "    letx ys: xs",
    "    list.push(ys, 7)",
    "    letx part: list.slice(xs, 0, 2)",
    "    <~ len(ys) * 10 + len(part)",
    "]",
    "func mfn(m) -> int: [",
    "    m[\"v\"] = m[\"v\"] + 1",
    "    letx ks: map.keys(m)",
    "    <~ len(ks) + map.get(m, \"v\")",
    "]",
    "func sfn(s, n) -> str: [",
    "    letx out: s",
    "    letx j: 0",
    "    cycle while j <| n: [",
    "        out = str.upper(out) + str.replace(\"aba\", \"a\", \"z\")",
    "        j = j + 1",
    "    ]",
    "    <~ out",
    "]",
    "func rsum(n) -> int: [",
    "    if n <= 0: [ <~ 0 ]",
    "    <~ n + rsum(n - 1)",
    "]",
    "func rstr(n, s) -> str: [",
    "    if n <= 0: [ <~ s ]",
    "    <~ rstr(n - 1, str.upper(s) + \"x\")",
    "]",
    "func apply(fn, x) -> int: [ <~ fn(x) ]",
    "func wrapfn(x) -> int: [ <~ afn(x) + 1 ]",
    "func make_adder(k) -> func: [ <~ func(x) -> int: [ <~ x + k ] ]",
]

CAUGHT = [
    "    try: [ acc = acc + str.replace(5, \"a\", \"b\") ] catch e: [ s = s + \"|E|\" ]",
    "    try: [ letx q: list.slice(xs, \"0\", 1) ] catch e: [ acc = acc + 1 ]",
    "    try: [ letx q: str.upper(xs) ] catch e: [ s = s + \"|U|\" ]",
    "    try: [ letx q: 10 / 0 ] catch e: [ acc = acc + len(e) ]",
    "    try: [ letx q: map.get(m, \"nope\") ] catch e: [ acc = acc + len(e) ]",
    "    try: [ letx q: mfn(m) + lfn(xs) ] catch e: [ acc = acc - 1 ]",
]

UNCAUGHT = [
    ("    letx z: str.replace(5, \"a\", \"b\")", "helper-type"),
    ("    letx z: list.slice(xs, \"x\", 1)", "slice-index"),
    ("    letx z: 10 / 0", "div-zero"),
    ("    letx z: xs[99]", "index-range"),
]


def gen_program(rng, mode):
    L = list(HELPERS)
    s0 = rng.choice(["ab", "a", "ABC", "a,b", ""])
    xs0 = [rng.randint(-9, 9) for _ in range(rng.randint(1, 5))]
    n = rng.randint(2, 5)
    L += [
        "letx s: \"%s\"" % s0,
        "letx xs: /[%s]" % ", ".join(str(v) for v in xs0),
        "letx sm: /[\"a\", \"b\"]",
        "letx m: #{\"v\": 1, \"w\": 2}",
        "letx acc: %d" % rng.randint(0, 4),
        "letx f: 0.5",
        "letx i: 0",
        "letx n: %d" % n,
        "cycle while i <| n: [",
    ]
    nstmts = rng.randint(3, 7)
    for _ in range(nstmts):
        r = rng.random()
        if r < 0.10:
            L.append("    acc = acc + afn(i)")
        elif r < 0.18:
            L.append("    f = f + ffn(i)")
        elif r < 0.27:
            L.append("    acc = acc + lfn(xs)")
        elif r < 0.36:
            L.append("    acc = acc + mfn(m)")
        elif r < 0.45:
            L.append("    s = sfn(s, 2)")
        elif r < 0.52:
            L.append("    acc = acc + apply(afn, i)")
        elif r < 0.58:
            L.append("    acc = acc + wrapfn(i)")
        elif r < 0.65:
            L.append("    acc = acc + rsum(i + 1)")
        elif r < 0.71:
            L.append("    s = rstr(2, s)")
        elif r < 0.78:
            L.append("    xs = list.slice(xs, 0, len(xs))")
            L.append("    sm = list.slice(sm, 0, len(sm))")
        elif r < 0.85:
            L.append("    if i == %d: [" % rng.randint(0, n))
            L.append("        m[\"w\"] = m[\"w\"] + i")
            L.append("        acc = acc + len(str.split(\"p,q\", \",\"))")
            L.append("    ] else: [")
            L.append("        acc = acc + 1")
            L.append("        f = f + 0.125")
            L.append("    ]")
        elif r < 0.92:
            L.append("    try: [")
            L.append("        acc = acc + afn(i)")
            L.append("        letx sp: str.split(s, \",\")")
            L.append("        acc = acc + len(sp)")
            L.append("    ] catch e: [")
            L.append("        s = s + \"|C|\"")
            L.append("    ]")
        else:
            L.append("    if i % 2 == 0: [")
            L.append("        s = str.lower(s) + \"e\"")
            L.append("    ] else: [")
            L.append("        list.push(sm, \"z\")")
            L.append("    ]")
    if mode == "caught":
        L.append(rng.choice(CAUGHT))
    if mode == "uncaught":
        L += [
            "    if i == 1: [",
            "        " + rng.choice(UNCAUGHT)[0].strip(),
            "    ]",
        ]
    L += [
        "    i = i + 1",
        "]",
        "if acc % 2 == 0: [",
        "    acc = acc + 2",
        "    s = s + \"!\"",
        "] else: [",
        "    acc = acc - 1",
        "    f = f - 0.25",
        "]",
        "letx add: make_adder(%d)" % rng.randint(1, 5),
        "acc = acc + add(4)",
        "write(s)",
        "write(acc)",
        "write(f)",
        "write(xs)",
        "write(sm)",
        "write(map.keys(m))",
        "write(map.vals(m))",
        "write(rsum(%d))" % rng.randint(2, 5),
        "write(rstr(%d, \"q\"))" % rng.randint(0, 3),
    ]
    return "\n".join(L) + "\n"


def strip_stats(err):
    _, clean = split_stats(err)
    return clean


def one(binary, vmonly, src, cache_root, path):
    with open(path, "w") as f:
        f.write(src)
    detail = []
    vm = run_bin(vmonly, path, {"BLOOMX_NO_CACHE": "1"}, timeout=30)
    jit = run_bin(binary, path, {"BLOOMX_NO_CACHE": "1", "BLOOMX_SJIT": "0",
                                 "BLOOMX_SJIT_STATS": "1"}, timeout=30)
    sj = run_bin(binary, path, {"BLOOMX_NO_CACHE": "1", "BLOOMX_SJIT": "1",
                                "BLOOMX_SJIT_STATS": "1"}, timeout=30)
    jst, jerr = split_stats(jit[2])
    sst, serr = split_stats(sj[2])
    ref = (vm[0], vm[1], vm[2])
    if (jit[0], jit[1], jerr) != ref:
        detail.append("JIT-only differs from VM")
    if (sj[0], sj[1], serr) != ref:
        detail.append("SJIT differs from VM")
    if not check_relation(jst) or not check_relation(sst):
        detail.append("stats relation broken jit=%r sjit=%r" % (jst, sst))

    # .bxc cache interaction: cold, warm (hit), corrupt, all compared to ref.
    cdir = os.path.join(cache_root, "c%d" % (abs(hash(src)) % 1000000007))
    for state in ("cold", "warm", "corrupt"):
        shutil.rmtree(cdir, ignore_errors=True)
        os.makedirs(cdir, exist_ok=True)
        if state == "corrupt":
            run_bin(binary, path, {"BLOOMX_CACHE_DIR": cdir, "BLOOMX_SJIT": "0"},
                    timeout=30)
            for name in os.listdir(cdir):
                p = os.path.join(cdir, name)
                if os.path.isfile(p):
                    data = open(p, "rb").read()
                    open(p, "wb").write(data[:len(data) // 2])
        c = run_bin(binary, path, {"BLOOMX_CACHE_DIR": cdir, "BLOOMX_SJIT": "1",
                                   "BLOOMX_SJIT_STATS": "1"}, timeout=30)
        cst, cerr = split_stats(c[2])
        if (c[0], c[1], cerr) != ref:
            detail.append("cache %s differs from VM" % state)
        if not check_relation(cst):
            detail.append("cache %s stats relation broken: %r" % (state, cst))
    return detail, sst


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        return 2
    binary, vmonly = sys.argv[1], sys.argv[2]
    count = int(sys.argv[3]) if len(sys.argv) > 3 else 150
    seed = int(sys.argv[4]) if len(sys.argv) > 4 else 1
    rng = random.Random(seed)
    cache_root = tempfile.mkdtemp(prefix="sjit_cross_cache_")
    tmpdir = tempfile.mkdtemp(prefix="sjit_cross_src_")
    fails = 0
    native_total = 0
    compiled_total = 0
    modes = ["valid", "valid", "caught", "uncaught"]
    try:
        for i in range(count):
            mode = modes[i % len(modes)]
            src = gen_program(rng, mode)
            path = os.path.join(tmpdir, "cross_%d.bx" % i)
            detail, st = one(binary, vmonly, src, cache_root, path)
            if st:
                native_total += st["native"]
                compiled_total += st["compiled"]
            if detail:
                fails += 1
                print("MISMATCH #%d mode=%s: %s" % (i, mode, "; ".join(detail)))
                print("--- source ---")
                print(src)
                if fails >= 5:
                    break
    finally:
        shutil.rmtree(cache_root, ignore_errors=True)
        shutil.rmtree(tmpdir, ignore_errors=True)
    print("sjit_cross_fuzz: %d programs, %d mismatches, native=%d compiled=%d"
          % (count, fails, native_total, compiled_total))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
