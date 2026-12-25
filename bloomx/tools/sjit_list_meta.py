#!/usr/bin/env python3
"""sjit_list_meta.py — metamorphic tests for Stage 3 list functions.

Each case is a program with two functions that must print the SAME value
built two different ways (e.g. a literal list vs. pushes, sort vs. known
sorted order, push+pop vs. unchanged, alias mutation observed through both
variables).  Every program is run on three engines (VM-only, JIT-only and
JIT+SJIT); stdout/stderr/exit status must be byte-identical across all three
and the two printed lines must be equal.  Each program must compile and run
at least one call natively.

Usage: tools/sjit_list_meta.py <bloomx> <vmonly>
"""
import os
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from sjit_harness import run_bin, split_stats, check_relation, STATS_RE

CASES = [
    dict(name="pushes_equal_literal", src=(
        'func ref(s) -> str: [\n'
        '    <~ str.join(/[1, 2, 3, 4], ",")\n'
        ']\n'
        'func alt(s) -> str: [\n'
        '    letx a: /[]\n'
        '    list.push(a, 1)\n'
        '    list.push(a, 2)\n'
        '    list.push(a, 3)\n'
        '    list.push(a, 4)\n'
        '    <~ str.join(a, ",")\n'
        ']\n'
        'write(ref("x"))\n'
        'write(alt("x"))\n')),
    dict(name="sorted_equal_known_order", src=(
        'func ref(s) -> str: [\n'
        '    letx a: /[3, 1, 2, 1]\n'
        '    list.sort(a)\n'
        '    <~ str.join(a, ",")\n'
        ']\n'
        'func alt(s) -> str: [\n'
        '    <~ str.join(/[1, 1, 2, 3], ",")\n'
        ']\n'
        'write(ref("x"))\n'
        'write(alt("x"))\n')),
    dict(name="reverse_push_sorted_equals_sorted", src=(
        'func ref(s) -> str: [\n'
        '    letx a: /[4, 3, 2, 1]\n'
        '    list.sort(a)\n'
        '    <~ str.join(a, ",")\n'
        ']\n'
        'func alt(s) -> str: [\n'
        '    letx a: /[]\n'
        '    list.push(a, 4)\n'
        '    list.push(a, 3)\n'
        '    list.push(a, 2)\n'
        '    list.push(a, 1)\n'
        '    list.sort(a)\n'
        '    <~ str.join(a, ",")\n'
        ']\n'
        'write(ref("x"))\n'
        'write(alt("x"))\n')),
    dict(name="push_then_pop_restores", src=(
        'func ref(s) -> str: [\n'
        '    <~ str.join(/[5, 6, 7], ",")\n'
        ']\n'
        'func alt(s) -> str: [\n'
        '    letx a: /[5, 6, 7]\n'
        '    list.push(a, 9)\n'
        '    letx p: list.pop(a)\n'
        '    <~ str.join(a, ",")\n'
        ']\n'
        'write(ref("x"))\n'
        'write(alt("x"))\n')),
    dict(name="alias_push_pop_restores_both", src=(
        'func ref(s) -> str: [\n'
        '    letx a: /[5, 6, 7]\n'
        '    <~ str.join(a, ",") + "|" + str.join(a, ",")\n'
        ']\n'
        'func alt(s) -> str: [\n'
        '    letx a: /[5, 6, 7]\n'
        '    letx b: a\n'
        '    list.push(b, 9)\n'
        '    letx p: list.pop(b)\n'
        '    <~ str.join(a, ",") + "|" + str.join(b, ",")\n'
        ']\n'
        'write(ref("x"))\n'
        'write(alt("x"))\n')),
    dict(name="alias_mutation_visible_both", src=(
        'func ref(s) -> str: [\n'
        '    <~ str.join(/[1, 2], ",") + "/" + str.join(/[1, 2, 9], ",")\n'
        ']\n'
        'func alt(s) -> str: [\n'
        '    letx a: /[1, 2]\n'
        '    letx b: a\n'
        '    list.push(b, 9)\n'
        '    <~ str.join(a, ",") + "/" + str.join(b, ",")\n'
        ']\n'
        'write(ref("x"))\n'
        'write(alt("x"))\n')),
    dict(name="write_then_read_equals_literal", src=(
        'func ref(s) -> str: [\n'
        '    <~ str.join(/[1, 9, 3], ",") + "9"\n'
        ']\n'
        'func alt(s) -> str: [\n'
        '    letx a: /[1, 2, 3]\n'
        '    a[1] = 9\n'
        '    <~ str.join(a, ",") + str.from(a[1])\n'
        ']\n'
        'write(ref("x"))\n'
        'write(alt("x"))\n')),
    dict(name="negative_index_equals_last", src=(
        'func ref(s) -> str: [\n'
        '    letx a: /[4, 5, 6]\n'
        '    <~ str.from(list.last(a))\n'
        ']\n'
        'func alt(s) -> str: [\n'
        '    letx a: /[4, 5, 6]\n'
        '    <~ str.from(a[-1])\n'
        ']\n'
        'write(ref("x"))\n'
        'write(alt("x"))\n')),
    dict(name="first_equals_index_zero", src=(
        'func ref(s) -> str: [\n'
        '    letx a: /["aa", "bb", "cc"]\n'
        '    <~ list.first(a)\n'
        ']\n'
        'func alt(s) -> str: [\n'
        '    letx a: /["aa", "bb", "cc"]\n'
        '    <~ a[0]\n'
        ']\n'
        'write(ref("x"))\n'
        'write(alt("x"))\n')),
    dict(name="split_sort_equals_sorted_literal", src=(
        'func ref(s) -> str: [\n'
        '    letx a: str.split("pear,apple,fig", ",")\n'
        '    list.sort(a)\n'
        '    <~ str.join(a, ",")\n'
        ']\n'
        'func alt(s) -> str: [\n'
        '    letx a: /["apple", "fig", "pear"]\n'
        '    <~ str.join(a, ",")\n'
        ']\n'
        'write(ref("x"))\n'
        'write(alt("x"))\n')),
    dict(name="join_split_roundtrip", src=(
        'func ref(s) -> str: [\n'
        '    <~ str.join(str.split(s, ","), ",")\n'
        ']\n'
        'func alt(s) -> str: [\n'
        '    <~ str.join(/["a", "b", "c"], ",")\n'
        ']\n'
        'write(ref("a,b,c"))\n'
        'write(alt("a,b,c"))\n')),
    dict(name="len_after_pushes_equals_literal_len", src=(
        'func ref(s) -> str: [\n'
        '    <~ str.from(len(/[1, 2, 3, 4, 5]))\n'
        ']\n'
        'func alt(s) -> str: [\n'
        '    letx a: /[]\n'
        '    list.push(a, 1)\n'
        '    list.push(a, 2)\n'
        '    list.push(a, 3)\n'
        '    list.push(a, 4)\n'
        '    list.push(a, 5)\n'
        '    <~ str.from(len(a))\n'
        ']\n'
        'write(ref("x"))\n'
        'write(alt("x"))\n')),
    dict(name="floats_sort_equals_known", src=(
        'func ref(s) -> str: [\n'
        '    letx a: /[2.5, -1.5, 0.5, 2.5]\n'
        '    list.sort(a)\n'
        '    <~ str.join(a, ",")\n'
        ']\n'
        'func alt(s) -> str: [\n'
        '    <~ str.join(/[-1.5, 0.5, 2.5, 2.5], ",")\n'
        ']\n'
        'write(ref("x"))\n'
        'write(alt("x"))\n')),
]


def run_case(binary, vmonly, sc):
    with tempfile.NamedTemporaryFile("w", suffix=".bx", delete=False) as f:
        f.write(sc["src"])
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
        det.append("stdout differs: vm=%r jit=%r sjit=%r" %
                   (vm[1], jit[1], sj[1]))
    if not (vm[2] == jerr == serr):
        det.append("stderr differs: vm=%r jit=%r sjit=%r" %
                   (vm[2], jerr, serr))
    if not check_relation(jst) or not check_relation(sst):
        det.append("stats relation broken: jit=%r sjit=%r" % (jst, sst))
    lines = sj[1].decode("utf-8", "replace").splitlines()
    if len(lines) != 2 or lines[0] != lines[1]:
        det.append("metamorphic mismatch: lines=%r" % (lines,))
    if sst is None or sst["native"] < 1 or sst["compiled"] < 2:
        det.append("not native enough: %r" % (sst,))
    return (not det), "\n".join(det), sst


def main():
    if len(sys.argv) < 3:
        print("usage: sjit_list_meta.py <bloomx> <vmonly>")
        return 2
    binary, vmonly = sys.argv[1], sys.argv[2]
    bad = 0
    for sc in CASES:
        ok, detail, st = run_case(binary, vmonly, sc)
        if ok:
            print("PASS [%s] native=%d compiled=%d  (%s)" %
                  (sc["name"], st["native"], st["compiled"],
                   sc["src"].splitlines()[0][:50]))
        else:
            bad += 1
            print("FAIL [%s]\n%s\n--- source ---\n%s" %
                  (sc["name"], detail, sc["src"]))
    print("sjit_list_meta: %d cases, %d failures" % (len(CASES), bad))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
