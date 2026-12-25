#!/usr/bin/env python3
"""sjit_fault_corpus.py — error/output parity for failing programs.

Fixed corpus of programs that fail at runtime (wrong types, bad arity,
str.repeat negative / too large, bad str.* arguments, errors inside
try/catch, uncaught errors, errors after earlier temporaries were built).
Every case must produce byte-identical stdout, stderr and exit status
between the VM-only build and JIT+SJIT (stats line stripped).

Usage: tools/sjit_fault_corpus.py <bloomx> <vmonly>
"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from sjit_harness import run_program

CASES = [
    # wrong argument types to string-named functions
    ('func f(s) -> str: [ <~ str.upper(s) ]\nwrite(f(1))\n', "int to str.upper"),
    ('func f(s) -> str: [ <~ str.upper(s) ]\nwrite(f(1.5))\n', "float to str.upper"),
    ('func f(s) -> str: [ <~ str.trim(s) ]\nwrite(f(true))\n', "bool to str.trim"),
    ('func f(s) -> str: [ <~ str.upper(s) ]\nwrite(f("ok"))\nwrite(f(1))\n', "native then wrong type"),
    ('func f(a, b) -> str: [ <~ a + b ]\nwrite(f("a", 1))\n', "str + int"),
    ('func f(a, b) -> str: [ <~ a + b ]\nwrite(f("a", "b"))\nwrite(f(1, 2))\n', "str concat then int concat"),
    ('func f(a, b) -> bool: [ <~ a <| b ]\nwrite(f(1, "a"))\n', "int vs str order"),
    ('func f(a, b) -> bool: [ <~ a <| b ]\nwrite(f(1.0, 2.0))\n', "float order"),
    ('func f(a, b) -> bool: [ <~ a == b ]\nwrite(f("a", 1))\n', "str == int"),
    ('func f(s, n) -> str: [ <~ str.repeat(s, n) ]\nwrite(f("a", "b"))\n', "repeat str count"),
    ('func f(s, n) -> str: [ <~ str.repeat(s, n) ]\nwrite(f("a", 1.5))\n', "repeat float count"),
    ('func f(s, n) -> str: [ <~ str.repeat(s, n) ]\nwrite(f(1, 2))\n', "repeat int str"),
    ('func f(s, n) -> str: [ <~ str.repeat(s, n) ]\nwrite(f("ab", -1))\n', "repeat negative"),
    ('func f(s, n) -> str: [ <~ str.repeat(s, n) ]\nwrite(f("ab", -100))\n', "repeat very negative"),
    ('func f(s, n) -> str: [ <~ str.repeat(s, n) ]\nwrite(f("ab", 50000000))\n', "repeat too large"),
    ('func f(s, n) -> str: [ <~ str.repeat(s, n) ]\nwrite(f("", 1000000))\nwrite(f("x", -5))\n', "empty huge ok then negative"),
    # bad str.* args
    ('func f(s) -> str: [ <~ str.from(s) + s ]\nwrite(f("x"))\n', "str.from(str)"),
    ('func f(s) -> str: [ <~ str.from(s) ]\nwrite(f([1, 2]))\n', "str.from(list)"),
    ('func f(s, p) -> bool: [ <~ str.starts_with(s, p) ]\nwrite(f("a", 1))\n', "starts_with int"),
    ('func f(s, p) -> bool: [ <~ str.has(s, p) ]\nwrite(f("abc", "b"))\nwrite(f(1, "b"))\n', "has int"),
    ('func f(s, d) -> str: [ <~ str.join(str.split(s, d), "|") ]\nwrite(f("a,b", 1))\n', "split int delim"),
    ('func f(s, d) -> str: [ <~ str.join(str.split(s, d), "|") ]\nwrite(f("a,b", ""))\nwrite(f(1, ","))\n', "split int str"),
    ('func f(s) -> int: [ <~ str.len(s) ]\nwrite(f(5))\n', "len(int)"),
    ('func f(s) -> int: [ <~ str.len(s) ]\nwrite(f("abc"))\nwrite(f(true))\n', "len ok then bool"),
    # arity / defaults
    ('func f(a, b) -> str: [ <~ a + b ]\nwrite(f("a"))\nwrite(f("a", "b", "c"))\n', "arity mismatch"),
    ('func f(a, b: "d") -> str: [ <~ a + b ]\nwrite(f("a"))\n', "default param"),
    # errors inside try/catch (caught; later code must still run)
    ('func f(s, n) -> str: [ <~ str.upper(s) + str.repeat("x", n) ]\n'
     'try: [ write(f("ab", -1)) ] catch e: [ write("c: " + str.from(e)) ]\n'
     'write(f("ab", 2))\n', "caught error then native ok"),
    ('func f(s, n) -> str: [ <~ str.repeat(s, n) + str.lower(s) ]\n'
     'try: [ write(f("ab", 50000000)) ] catch e: [ write("c: " + str.from(e)) ]\n',
     "caught repeat too large"),
    ('func f(s) -> str: [\n    letx t: str.upper(s)\n    <~ str.repeat(t, -1)\n]\n'
     'try: [ write(f("abc")) ] catch e: [ write("c: " + str.from(e)) ]\n',
     "caught error with local"),
    ('func f(s, n) -> str: [ <~ str.upper(s) + str.repeat("x", n) + str.lower(s) ]\n'
     'try: [ write(f("abc", -1)) ] catch e: [ write("c: " + str.from(e)) ]\n'
     'try: [ write(f("abc", 1)) ] catch e: [ write("c2: " + str.from(e)) ]\n',
     "error with earlier temp then success"),
    ('func g(s, d) -> str: [ <~ str.join(str.split(s, d), "|") ]\n'
     'func f(s, n) -> str: [ <~ g(s, ",") + str.repeat("x", n) ]\n'
     'try: [ write(f("a,b", -1)) ] catch e: [ write("c: " + str.from(e)) ]\n',
     "error after nested call"),
    # errors inside branches
    ('func f(s, n) -> str: [\n    if str.len(s) |> 1: [\n        <~ str.repeat(s, n)\n    ]\n    <~ s\n]\n'
     'try: [ write(f("ab", -1)) ] catch e: [ write("c: " + str.from(e)) ]\n'
     'write(f("ab", 2))\n', "error in if branch"),
    ("func f(s, n) -> str: [\n    if str.len(s) |> 100: [\n        <~ str.repeat(s, n)\n    ] else: [\n        <~ str.upper(s)\n    ]\n]\n"
     'write(f("ab", -1))\n', "error in untaken branch not raised"),
    # uncaught error -> exit status and stderr line:col
    ('func f(s, n) -> str: [ <~ str.repeat(s, n) ]\nwrite("before")\nwrite(f("a", -1))\n',
     "uncaught repeat negative"),
    ('func f(s) -> str: [ <~ str.upper(s) ]\nwrite(f(9))\n', "uncaught type error"),
    # ── Stage 3: list fault cases ──────────────────────────────────────────
    ('func f(s, i) -> int: [\n    letx a: /[1, 2, 3]\n    <~ a[i]\n]\n'
     'write(f("t", 0))\n'
     'try: [ write(f("t", 5)) ] catch e: [ write("c: " + str.from(e)) ]\n',
     "list OOR read caught with success"),
    ('func f(s, i) -> int: [\n    letx a: /[1, 2, 3]\n    <~ a[i]\n]\n'
     'write(f("t", -1))\n'
     'try: [ write(f("t", -4)) ] catch e: [ write("c: " + str.from(e)) ]\n',
     "list negative OOR read caught"),
    ('func f(s, i) -> list: [\n    letx a: /[1, 2]\n    letx b: a\n    a[i] = 50\n'
     '    <~ b\n]\n'
     'try: [ write(f("t", 5)) ] catch e: [ write("c: " + str.from(e)) ]\n'
     'write(f("t", 1))\n',
     "list OOR write caught, alias state unchanged"),
    ('func rd(s, i) -> int: [\n    letx a: /[10, 20]\n    <~ a[i]\n]\n'
     'func wr(s, i) -> int: [\n    letx a: /[10, 20]\n    a[i] = 7\n    <~ len(a)\n]\n'
     'try: [ write(rd("t", "x")) ] catch e: [ write("r: " + str.from(e)) ]\n'
     'try: [ write(wr("t", "x")) ] catch e: [ write("w: " + str.from(e)) ]\n',
     "list index type errors (read vs write wording)"),
    ('func f(s, k) -> int: [\n    letx a: /[7]\n    letx x: list.pop(a)\n'
     '    if k: [\n        <~ list.pop(a)\n    ]\n    <~ 0\n]\n'
     'try: [ write(f("t", true)) ] catch e: [ write("c: " + str.from(e)) ]\n'
     'write(f("t", false))\n',
     "list pop on empty caught + ok path"),
    ('func f(s, k) -> int: [\n    letx a: /[7]\n    letx x: list.pop(a)\n'
     '    if k == 0: [\n        <~ list.first(a)\n    ] elif k == 1: [\n'
     '        <~ list.last(a)\n    ]\n    <~ 0\n]\n'
     'try: [ write(f("t", 0)) ] catch e: [ write("f: " + str.from(e)) ]\n'
     'try: [ write(f("t", 1)) ] catch e: [ write("l: " + str.from(e)) ]\n'
     'write(f("t", 2))\n',
     "list first/last on empty caught"),
    ('func one(s) -> list: [\n    letx a: /[true]\n    list.sort(a)\n    <~ a\n]\n'
     'func two(s) -> list: [\n    letx b: /[true, false]\n    list.sort(b)\n    <~ b\n]\n'
     'write(one("t"))\n'
     'try: [ write(two("t")) ] catch e: [ write("c: " + str.from(e)) ]\n',
     "list sort bool len-1 ok, len-2 error"),
    ('func f(s) -> list: [\n    letx a: /[1, 2]\n    list.push(a, "x")\n    <~ a\n]\n'
     'write(f("t"))\n', "mixed push declines to VM"),
    ('func f(s) -> list: [\n    letx a: /[1, 2]\n    a[0] = "x"\n    <~ a\n]\n'
     'write(f("t"))\n', "mixed index write declines to VM"),
    ('func f(s) -> list: [\n    letx a: /[]\n    letx b: a\n    list.push(b, 5)\n    <~ b\n]\n'
     'write(f("t"))\n', "untyped alias push declines to VM"),
    ('func f(s) -> list: [\n    letx a: /[[1, 2], [3]]\n    a[0][1] = 9\n    <~ a\n]\n'
     'write(f("t"))\n', "nested index-assign target declines to VM"),
    ('func f(s) -> list: [\n    letx a: /[1]\n    list.push(a[0], 2)\n    <~ a\n]\n'
     'try: [ write(f("t")) ] catch e: [ write("c: " + str.from(e)) ]\n',
     "list.push non-identifier arg declines / errors identically"),
    ('func f(s, i) -> int: [\n    letx a: /[10, 20, 30]\n    <~ a[i]\n]\n'
     'write(f("t", 1))\nwrite(f("t", 9))\n', "uncaught list OOR read"),
    ('func f(s, i) -> list: [\n    letx a: /[1, 2]\n    a[i] = 7\n    <~ a\n]\n'
     'write(f("t", 0))\nwrite(f("t", 9))\n', "uncaught list OOR write"),
    ('func f(s) -> int: [\n    letx a: /[1]\n    letx p: list.pop(a)\n'
     '    <~ list.pop(a)\n]\nwrite(f("t"))\n', "uncaught list empty pop"),
    # ── Stage 4: map fault cases ───────────────────────────────────────────
    ('func f(tag, n) -> str: [\n    letx m: #{"a": 1, "b": 2}\n'
     '    <~ str.repeat(str.join(map.keys(m), ","), n)\n]\n'
     'try: [ write(f("t", -1)) ] catch e: [ write("c: " + str.from(e)) ]\n'
     'write(f("t", 2))\n', "map native error caught then ok"),
    ('func f(tag, n) -> str: [\n    letx m: #{"a": 1, "b": 2}\n'
     '    <~ str.repeat(str.join(map.keys(m), ","), n)\n]\n'
     'write(f("t", 2))\nwrite(f("t", -1))\n', "uncaught map native error"),
    ('func work(tag, i) -> str: [\n    letx m: #{"a": 1, "b": 2}\n'
     '    <~ m[i]\n]\n'
     'write(work("t", 0))\nwrite(work("t", 1))\n'
     'try: [ write(work("t", 5)) ] catch e: [ write("c: " + str.from(e)) ]\n',
     "map int-key position read caught"),
    ('func work(tag, i) -> str: [\n    letx m: #{"a": 1, "b": 2}\n'
     '    <~ m[i]\n]\n'
     'write(work("t", 0))\nwrite(work("t", 5))\n',
     "uncaught map int-key out of range"),
    ('func wr(tag, i) -> int: [\n    letx m: #{"a": 1}\n    m[i] = 2\n'
     '    <~ map.len(m)\n]\n'
     'write(wr("t", 0))\nwrite(wr("t", 1))\n', "map index write wording"),
    ('func work(tag) -> str: [\n    letx m: #{"a": 1}\n'
     '    <~ str.from(m["missing"]) + ":" + str.from(map.get(m, "zz")) + ":" + '
     'str.from(map.has(m, "missing"))\n]\n'
     'write(work("t"))\n', "map missing key read none parity"),
    ('func work(tag) -> str: [\n    letx m: #{"a": "x"}\n    letx b: m\n'
     '    b["a"] = "y"\n    map.del(b, "nope")\n'
     '    <~ m["a"] + b["a"] + str.from(map.len(m)) + str.from(map.len(b))\n]\n'
     'write(work("t"))\n', "map alias del missing no split"),
]


def main():
    if len(sys.argv) < 3:
        print("usage: sjit_fault_corpus.py <bloomx> <vmonly>")
        return 2
    binary, vmonly = sys.argv[1], sys.argv[2]
    bad = 0
    native_seen = 0
    errors_seen = 0
    for i, (src, label) in enumerate(CASES):
        r = run_program(src, binary, vmonly)
        st = r["stats"] or {}
        native_seen += st.get("native", 0)
        errors_seen += st.get("errors", 0)
        if not r["ok"]:
            bad += 1
            print("FAIL [%d] %s:\n%s\n%s" % (i, label, src, r["detail"]))
    print("sjit_fault_corpus: %d cases, %d mismatches, native=%d errors=%d" %
          (len(CASES), bad, native_seen, errors_seen))
    if errors_seen == 0:
        print("FAIL: no fault case exercised the native error path")
        return 1
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
