#!/usr/bin/env python3
"""sjit_valid_corpus.py — valid-program corpus (no expected errors).

Generates string-function programs mixing types, unicode, escapes, empty and
large strings, str.from(int/float/bool), split/join, int comparisons, if /
elif / else and not.  Every program must succeed under both VM-only and
JIT+SJIT with byte-identical output; a sample must actually execute natively.

Usage: tools/sjit_valid_corpus.py <bloomx> <vmonly> [count] [seed]
"""
import os
import random
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from sjit_harness import run_program

STR_LITS = ['""', '"a"', '"abc"', '"Hello"', '"  pad  "', '"héllo"', '"a,b,,c"',
            '"x:y"', '"MiXeD"', '"line\\nbreak"', '"tab\\there"', '"q\\"q"',
            '"\\u00e9\\u00e8"', '"zzz"']
INT_LITS = ["0", "1", "-1", "2", "7", "1000000"]
FLOAT_LITS = ["0.5", "-1.25", "2.0", "3.14159"]
BOOL_LITS = ["true", "false"]


def gen_func(rng, idx):
    kind = rng.randrange(15)
    if kind == 0:  # greet-style concat + if len
        return ("func f%d(s) -> str: [\n"
                "    letx out: \"Hi \"\n"
                "    out = out + str.upper(s)\n"
                "    if str.len(s) |> 2: [\n"
                "        out = out + \"!\"\n"
                "    ] else: [\n"
                "        out = out + \"?\"\n"
                "    ]\n"
                "    <~ out\n"
                "]\n" % idx, 'write(f%d(%s))\n' % (idx, rng.choice(STR_LITS)))
    if kind == 1:  # comparison returning bool
        op = rng.choice(["<|", "|>", "<=", ">=", "==", "!="])
        return ("func f%d(a, b) -> bool: [ <~ a %s b ]\n" % (idx, op),
                'write(f%d(%s, %s))\n' % (idx, rng.choice(STR_LITS),
                                          rng.choice(STR_LITS)))
    if kind == 2:  # trim/upper/lower chain
        f1, f2 = rng.sample(["str.upper", "str.lower", "str.trim"], 2)
        return ("func f%d(s) -> str: [ <~ %s(%s(s)) ]\n" % (idx, f1, f2),
                'write(f%d(%s))\n' % (idx, rng.choice(STR_LITS)))
    if kind == 3:  # str.from on int/float/bool
        a, b = rng.choice(INT_LITS), rng.choice(FLOAT_LITS)
        c = rng.choice(BOOL_LITS)
        return ("func f%d(i, x, b) -> str: [ <~ str.from(i) + \":\" + "
                "str.from(x) + \":\" + str.from(b) ]\n" % idx,
                'write(f%d(%s, %s, %s))\n' % (idx, a, b, c))
    if kind == 4:  # split/join
        return ("func f%d(s, d) -> str: [ <~ str.join(str.split(s, d), \"|\") ]\n"
                % idx,
                'write(f%d(%s, %s))\n' % (idx, rng.choice(STR_LITS),
                                          rng.choice(['","', '":"', '"o"', '""', '" "'])))
    if kind == 5:  # index / has / starts_with / ends_with
        fn = rng.choice(["str.index", "str.has", "str.starts_with", "str.ends_with"])
        return ("func f%d(s, p) -> %s: [ <~ %s(s, p) ]\n" %
                (idx, "int" if fn == "str.index" else "bool", fn),
                'write(f%d(%s, %s))\n' % (idx, rng.choice(STR_LITS),
                                          rng.choice(['"a"', '"l"', '""', '"zzz"', '"é"', '","'])))
    if kind == 6:  # repeat small count (and empty huge if safe)
        if rng.random() < 0.3:
            return ("func f%d(s, n) -> str: [ <~ str.repeat(s, n) ]\n" % idx,
                    'write(str.len(f%d("", 1000000)))\n' % idx)
        return ("func f%d(s, n) -> str: [ <~ str.repeat(s, n) ]\n" % idx,
                'write(f%d(%s, %d))\n' % (idx, rng.choice(STR_LITS), rng.randint(0, 4)))
    if kind == 7:  # nested if / elif / else with bool ops
        return ("func f%d(s) -> str: [\n"
                "    if str.has(s, \"a\"): [\n"
                "        <~ str.upper(s)\n"
                "    ] elif str.starts_with(s, \"H\"): [\n"
                "        <~ str.lower(s)\n"
                "    ] else: [\n"
                "        <~ str.trim(s)\n"
                "    ]\n"
                "]\n" % idx,
                'write(f%d(%s))\n' % (idx, rng.choice(STR_LITS)))
    if kind == 9:  # list literal + push + sort + join
        return ("func f%d(s) -> str: [\n"
                "    letx a: /[3, 1, 2]\n"
                "    list.push(a, 4)\n"
                "    list.sort(a)\n"
                "    <~ str.join(a, \",\")\n"
                "]\n" % idx,
                'write(f%d("x"))\n' % idx)
    if kind == 10:  # alias + COW split + sort both sides
        return ("func f%d(s) -> str: [\n"
                "    letx a: /[\"b\", \"a\"]\n"
                "    letx b: a\n"
                "    list.push(b, \"c\")\n"
                "    list.sort(b)\n"
                "    <~ str.join(a, \"|\") + \"/\" + str.join(b, \"|\")\n"
                "]\n" % idx,
                'write(f%d("x"))\n' % idx)
    if kind == 11:  # split + sort + first/last/join, empty-checked
        return ("func f%d(s, d) -> str: [\n"
                "    letx a: str.split(s, d)\n"
                "    list.sort(a)\n"
                "    if len(a) |> 0: [\n"
                "        <~ list.first(a) + \":\" + list.last(a) + \":\" + str.join(a, \",\")\n"
                "    ]\n"
                "    <~ \"empty\"\n"
                "]\n" % idx,
                'write(f%d(%s, %s))\n' % (idx, rng.choice(STR_LITS),
                                          rng.choice(['","', '":"', '"o"', '""', '" "'])))
    if kind == 12:  # fresh /[] + pushes + negative write + pop
        return ("func f%d(s, i) -> str: [\n"
                "    letx a: /[]\n"
                "    list.push(a, 1)\n"
                "    list.push(a, 2)\n"
                "    a[-1] = i\n"
                "    letx p: list.pop(a)\n"
                "    <~ str.join(a, \",\") + \":\" + str.from(p)\n"
                "]\n" % idx,
                'write(f%d("x", %s))\n' % (idx, rng.choice(INT_LITS)))
    if kind == 13:  # map literal + write + delete + re-add + keys/vals/len
        return ("func f%d(s) -> str: [\\n"
                "    letx m: #{\"a\": 1, \"b\": 2, \"c\": 3}\\n"
                "    m[\"d\"] = 4\\n"
                "    map.del(m, \"b\")\\n"
                "    m[\"b\"] = 9\\n"
                "    <~ str.from(m[\"a\"]) + \":\" + str.from(m[\"b\"]) + \":\" + "
                "str.join(map.keys(m), \",\") + \":\" + str.join(map.vals(m), \",\") + "
                "\":\" + str.from(map.len(m))\\n"
                "]\\n" % idx,
                'write(f%d("x"))\\n' % idx)
    if kind == 14:  # map alias split + delete + map.get
        return ("func f%d(s) -> str: [\\n"
                "    letx a: #{\"k\": \"v\", \"z\": \"q\"}\\n"
                "    letx b: a\\n"
                "    b[\"k\"] = \"w\"\\n"
                "    map.del(a, \"z\")\\n"
                "    <~ map.get(a, \"k\") + \"|\" + b[\"k\"] + \"|\" + "
                "str.join(map.keys(a), \",\") + \"/\" + str.join(map.keys(b), \",\")\\n"
                "]\\n" % idx,
                'write(f%d("x"))\\n' % idx)
    # negated bool / equality of bools
    return ("func f%d(a, b, x) -> str: [\n"
            "    letx t: a == b\n"
            "    if not t: [\n"
            "        <~ str.from(a) + str.from(b)\n"
            "    ]\n"
            "    <~ str.from(x)\n"
            "]\n" % idx,
            'write(f%d(%s, %s, %s))\n' % (idx, rng.choice(STR_LITS),
                                          rng.choice(STR_LITS),
                                          rng.choice(INT_LITS + FLOAT_LITS + BOOL_LITS)))


def main():
    if len(sys.argv) < 3:
        print("usage: sjit_valid_corpus.py <bloomx> <vmonly> [count] [seed]")
        return 2
    binary, vmonly = sys.argv[1], sys.argv[2]
    count = int(sys.argv[3]) if len(sys.argv) > 3 else 120
    seed = int(sys.argv[4]) if len(sys.argv) > 4 else 1
    rng = random.Random(seed)
    bad = 0
    native_progs = 0
    compiled_total = 0
    for i in range(count):
        nf = rng.randint(1, 4)
        src = ""
        for k in range(nf):
            body, call = gen_func(rng, k)
            src += body + call
        r = run_program(src, binary, vmonly)
        if not r["ok"]:
            bad += 1
            print("FAIL case %d:\n%s\n%s" % (i, src, r["detail"]))
            if bad >= 5:
                break
        st = r["stats"] or {}
        if st.get("native", 0) > 0:
            native_progs += 1
        compiled_total += st.get("compiled", 0)
    print("sjit_valid_corpus: %d programs, %d mismatches, %d ran native, "
          "%d specs compiled" % (count, bad, native_progs, compiled_total))
    if bad == 0 and count > 0 and native_progs == 0:
        print("FAIL: no valid program ran natively (SJIT not active?)")
        return 1
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
