#!/usr/bin/env python3
"""sjit_map_meta.py — metamorphic tests for Stage 4 map functions.

Each case is a program with two functions that must print the SAME value
built two different ways (e.g. a map literal vs. empty map + writes, a
delete vs. a literal without the key, an alias split vs. two literals,
map.get vs. m[k]).  Every program is run on three engines (VM-only, JIT-only
and JIT+SJIT); stdout/stderr/exit status must be byte-identical across all
three, the two printed lines must be equal, and both functions must compile
and run natively.

Usage: tools/sjit_map_meta.py <bloomx> <vmonly>
"""
import os
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from sjit_harness import run_bin, split_stats, check_relation

CASES = [
    dict(name="literal_equals_empty_plus_writes", src=(
        'func ref(s) -> str: [\n'
        '    letx m: #{"a": 1, "b": 2}\n'
        '    <~ str.from(m["a"]) + ":" + str.from(m["b"]) + ":" + str.join(map.keys(m), ",")\n'
        ']\n'
        'func alt(s) -> str: [\n'
        '    letx m: #{}\n'
        '    m["a"] = 1\n'
        '    m["b"] = 2\n'
        '    <~ str.from(m["a"]) + ":" + str.from(m["b"]) + ":" + str.join(map.keys(m), ",")\n'
        ']\n'
        'write(ref("x"))\n'
        'write(alt("x"))\n')),
    dict(name="overwrite_equals_literal", src=(
        'func ref(s) -> str: [\n'
        '    letx m: #{"a": 1, "b": 9}\n'
        '    <~ str.join(map.keys(m), ",") + "=" + str.join(map.vals(m), ",")\n'
        ']\n'
        'func alt(s) -> str: [\n'
        '    letx m: #{"a": 1, "b": 2}\n'
        '    m["b"] = 9\n'
        '    <~ str.join(map.keys(m), ",") + "=" + str.join(map.vals(m), ",")\n'
        ']\n'
        'write(ref("x"))\n'
        'write(alt("x"))\n')),
    dict(name="del_equals_literal_without_key", src=(
        'func ref(s) -> str: [\n'
        '    letx m: #{"a": 1, "c": 3}\n'
        '    <~ str.join(map.keys(m), ",") + ":" + str.from(map.len(m))\n'
        ']\n'
        'func alt(s) -> str: [\n'
        '    letx m: #{"a": 1, "b": 2, "c": 3}\n'
        '    map.del(m, "b")\n'
        '    <~ str.join(map.keys(m), ",") + ":" + str.from(map.len(m))\n'
        ']\n'
        'write(ref("x"))\n'
        'write(alt("x"))\n')),
    dict(name="duplicate_literal_equals_rewrite", src=(
        'func ref(s) -> str: [\n'
        '    letx m: #{"a": 3, "b": 2}\n'
        '    <~ str.from(m["a"]) + ":" + str.join(map.keys(m), ",")\n'
        ']\n'
        'func alt(s) -> str: [\n'
        '    letx m: #{"a": 1, "b": 2, "a": 3}\n'
        '    <~ str.from(m["a"]) + ":" + str.join(map.keys(m), ",")\n'
        ']\n'
        'write(ref("x"))\n'
        'write(alt("x"))\n')),
    dict(name="alias_split_equals_two_literals", src=(
        'func ref(s) -> str: [\n'
        '    letx a: #{"a": 1, "b": 2}\n'
        '    letx b: #{"a": 1, "b": 2, "c": 3}\n'
        '    <~ str.join(map.keys(a), ",") + "/" + str.join(map.keys(b), ",")\n'
        ']\n'
        'func alt(s) -> str: [\n'
        '    letx a: #{"a": 1, "b": 2}\n'
        '    letx b: a\n'
        '    b["c"] = 3\n'
        '    <~ str.join(map.keys(a), ",") + "/" + str.join(map.keys(b), ",")\n'
        ']\n'
        'write(ref("x"))\n'
        'write(alt("x"))\n')),
    dict(name="get_equals_index", src=(
        'func ref(s) -> str: [\n'
        '    letx m: #{"a": "hi", "b": "yo"}\n'
        '    <~ m["a"] + m["b"]\n'
        ']\n'
        'func alt(s) -> str: [\n'
        '    letx m: #{"a": "hi", "b": "yo"}\n'
        '    <~ map.get(m, "a") + map.get(m, "b")\n'
        ']\n'
        'write(ref("x"))\n'
        'write(alt("x"))\n')),
    dict(name="keys_equals_manual_order", src=(
        'func ref(s) -> str: [\n'
        '    <~ "a,c,d,b"\n'
        ']\n'
        'func alt(s) -> str: [\n'
        '    letx m: #{"a": 1, "b": 2, "c": 3}\n'
        '    m["d"] = 4\n'
        '    map.del(m, "b")\n'
        '    m["b"] = 20\n'
        '    <~ str.join(map.keys(m), ",")\n'
        ']\n'
        'write(ref("x"))\n'
        'write(alt("x"))\n')),
    dict(name="has_after_del_equals_false", src=(
        'func ref(s) -> str: [\n'
        '    <~ str.from(false) + str.from(true)\n'
        ']\n'
        'func alt(s) -> str: [\n'
        '    letx m: #{"a": 1, "b": 2}\n'
        '    map.del(m, "a")\n'
        '    <~ str.from(map.has(m, "a")) + str.from(map.has(m, "b"))\n'
        ']\n'
        'write(ref("x"))\n'
        'write(alt("x"))\n')),
    dict(name="vals_order_equals_known", src=(
        'func ref(s) -> str: [\n'
        '    <~ "1,2,3,4"\n'
        ']\n'
        'func alt(s) -> str: [\n'
        '    letx m: #{"a": 1, "b": 2, "c": 3}\n'
        '    m["b"] = 9\n'
        '    m["b"] = 2\n'
        '    m["d"] = 4\n'
        '    <~ str.join(map.vals(m), ",")\n'
        ']\n'
        'write(ref("x"))\n'
        'write(alt("x"))\n')),
    dict(name="del_missing_equals_noop", src=(
        'func ref(s) -> str: [\n'
        '    letx m: #{"a": 1, "b": 2}\n'
        '    <~ str.join(map.keys(m), ",") + ":" + str.from(map.len(m))\n'
        ']\n'
        'func alt(s) -> str: [\n'
        '    letx m: #{"a": 1, "b": 2}\n'
        '    map.del(m, "zz")\n'
        '    map.del(m, "b")\n'
        '    map.del(m, "b")\n'
        '    m["b"] = 2\n'
        '    <~ str.join(map.keys(m), ",") + ":" + str.from(map.len(m))\n'
        ']\n'
        'write(ref("x"))\n'
        'write(alt("x"))\n')),
    dict(name="len_equals_key_count", src=(
        'func ref(s) -> str: [\n'
        '    letx m: #{"a": 1, "b": 2, "c": 3}\n'
        '    <~ str.from(map.len(m))\n'
        ']\n'
        'func alt(s) -> str: [\n'
        '    letx m: #{"a": 1, "b": 2, "c": 3}\n'
        '    <~ str.from(len(m))\n'
        ']\n'
        'write(ref("x"))\n'
        'write(alt("x"))\n')),
    dict(name="branch_same_key_equals_literal", src=(
        'func ref(s) -> str: [\n'
        '    letx m: #{"a": 1, "b": 2, "c": 30}\n'
        '    <~ str.from(m["c"]) + ":" + str.join(map.keys(m), ",")\n'
        ']\n'
        'func alt(flag, tag, s) -> str: [\n'
        '    letx m: #{"a": 1, "b": 2}\n'
        '    if flag: [\n'
        '        m["c"] = 30\n'
        '    ] else: [\n'
        '        m["c"] = 30\n'
        '    ]\n'
        '    <~ str.from(m["c"]) + ":" + str.join(map.keys(m), ",")\n'
        ']\n'
        'func alt2(s) -> str: [\n'
        '    letx m: #{"a": 1, "b": 2, "c": 30}\n'
        '    <~ str.from(m["c"]) + ":" + str.join(map.keys(m), ",")\n'
        ']\n'
        'write(alt(true, "x", "s"))\n'
        'write(alt2("x"))\n'
        'write(ref("x"))\n')),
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
    if sc["name"] == "branch_same_key_equals_literal":
        if len(lines) != 3 or not (lines[0] == lines[1] == lines[2]):
            det.append("metamorphic mismatch: lines=%r" % (lines,))
    elif len(lines) != 2 or lines[0] != lines[1]:
        det.append("metamorphic mismatch: lines=%r" % (lines,))
    if sst is None or sst["native"] < 2 or sst["compiled"] < 2:
        det.append("not native enough: %r" % (sst,))
    return (not det), "\n".join(det), sst


def main():
    if len(sys.argv) < 3:
        print("usage: sjit_map_meta.py <bloomx> <vmonly>")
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
    print("sjit_map_meta: %d cases, %d failures" % (len(CASES), bad))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
