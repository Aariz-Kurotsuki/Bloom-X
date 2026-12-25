#!/usr/bin/env python3
"""sjit_call_meta.py — metamorphic tests for Stage 5a/5b inline calls.

Each case is a program with two functions that must print the SAME value
built two different ways: one uses a direct call to a pure leaf callee (so
the caller compiles with the callee inlined), the other writes the callee's
body out by hand in the caller (no call at all).  Stage 5b cases do the same
through a function-valued parameter (`f(s)` with the helper passed in, two
helper identities / two inline-cached specs) and a `letx f: helper` local
function alias.  Every program is run on three engines (VM-only, JIT-only
and JIT+SJIT); stdout/stderr/exit status must be byte-identical across all
three, the printed lines must be equal, and both functions must compile and
run natively.

Usage: tools/sjit_call_meta.py <bloomx> <vmonly> [name-filter]
"""
import os
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from sjit_harness import run_bin, split_stats, check_relation

CASES = [
    dict(
        name="str_leaf_vs_hand_inlined",
        src=(
            'func shout(s) -> str: [\n'
            '    letx t: str.upper(s)\n'
            '    <~ t + "!"\n'
            ']\n'
            'func called(s) -> str: [\n'
            '    <~ shout(s) + "?"\n'
            ']\n'
            'func manual(s) -> str: [\n'
            '    letx t: str.upper(s)\n'
            '    <~ t + "!" + "?"\n'
            ']\n'
            'write(called("hi"))\n'
            'write(manual("hi"))\n'
            'write(called("yo"))\n'
            'write(manual("yo"))\n'
        )),
    dict(
        name="fresh_locals_shadow_vs_manual",
        src=(
            'func f(x) -> str: [\n'
            '    letx t: x + "!"\n'
            '    <~ t\n'
            ']\n'
            'func g(x) -> str: [\n'
            '    letx t: x + "?"\n'
            '    letx r: f(x)\n'
            '    <~ t + r\n'
            ']\n'
            'func manual(x) -> str: [\n'
            '    <~ x + "?" + x + "!"\n'
            ']\n'
            'write(g("a"))\n'
            'write(manual("a"))\n'
        )),
    dict(
        name="list_push_cow_vs_manual",
        src=(
            'func pushone(xs) -> list: [\n'
            '    list.push(xs, "z")\n'
            '    <~ xs\n'
            ']\n'
            'func called(tag) -> str: [\n'
            '    letx base: str.split(tag, ",")\n'
            '    letx got: pushone(base)\n'
            '    <~ str.join(base, ",") + "|" + str.join(got, ",")\n'
            ']\n'
            'func manual(tag) -> str: [\n'
            '    letx base: str.split(tag, ",")\n'
            '    letx got: base\n'
            '    list.push(got, "z")\n'
            '    <~ str.join(base, ",") + "|" + str.join(got, ",")\n'
            ']\n'
            'write(called("a,b"))\n'
            'write(manual("a,b"))\n'
        )),
    dict(
        name="map_write_cow_vs_manual",
        src=(
            'func bump(m) -> map: [\n'
            '    m["c"] = 3\n'
            '    <~ m\n'
            ']\n'
            'func called(tag) -> str: [\n'
            '    letx base: #{"a": 1, "b": 2}\n'
            '    letx g: bump(base)\n'
            '    <~ str.join(map.keys(base), ",") + "|" + str.join(map.keys(g), ",")\n'
            ']\n'
            'func manual(tag) -> str: [\n'
            '    letx base: #{"a": 1, "b": 2}\n'
            '    letx g: base\n'
            '    g["c"] = 3\n'
            '    <~ str.join(map.keys(base), ",") + "|" + str.join(map.keys(g), ",")\n'
            ']\n'
            'write(called("t"))\n'
            'write(manual("t"))\n'
        )),
    dict(
        name="if_letx_callee_vs_manual",
        src=(
            'func pick(s, flag) -> str: [\n'
            '    letx out: s\n'
            '    if flag: [ out = str.upper(s) ]\n'
            '    <~ out\n'
            ']\n'
            'func called(s, flag) -> str: [\n'
            '    <~ pick(s, flag) + "/" + pick(s, not flag)\n'
            ']\n'
            'func manual(s, flag) -> str: [\n'
            '    letx o1: s\n'
            '    if flag: [ o1 = str.upper(s) ]\n'
            '    letx o2: s\n'
            '    if not flag: [ o2 = str.upper(s) ]\n'
            '    <~ o1 + "/" + o2\n'
            ']\n'
            'write(called("ab", true))\n'
            'write(manual("ab", true))\n'
        )),
    dict(
        name="nested_argument_calls_vs_manual",
        src=(
            'func up(s) -> str: [\n'
            '    <~ str.upper(s)\n'
            ']\n'
            'func bracket(s) -> str: [\n'
            '    <~ "[" + s + "]"\n'
            ']\n'
            'func called(s) -> str: [\n'
            '    <~ bracket(up(s))\n'
            ']\n'
            'func manual(s) -> str: [\n'
            '    <~ "[" + str.upper(s) + "]"\n'
            ']\n'
            'write(called("ab"))\n'
            'write(manual("ab"))\n'
        )),
    dict(
        name="caught_error_callee_vs_manual",
        nlines=4,
        src=(
            'func pop2(xs) -> list: [\n'
            '    letx a: list.pop(xs)\n'
            '    letx b: list.pop(xs)\n'
            '    <~ xs\n'
            ']\n'
            'func called(s) -> str: [\n'
            '    <~ str.join(pop2(str.split(s, ",")), ",")\n'
            ']\n'
            'func manual(s) -> str: [\n'
            '    letx xs: str.split(s, ",")\n'
            '    letx a: list.pop(xs)\n'
            '    letx b: list.pop(xs)\n'
            '    <~ str.join(xs, ",")\n'
            ']\n'
            'try: [ write("v:" + called("a,b,c")) ] catch e: [ write("e:" + e) ]\n'
            'try: [ write("v:" + manual("a,b,c")) ] catch e: [ write("e:" + e) ]\n'
            'try: [ write("v:" + called("a")) ] catch e: [ write("e:" + e) ]\n'
            'try: [ write("v:" + manual("a")) ] catch e: [ write("e:" + e) ]\n'
        )),
    dict(
        name="two_callees_order_vs_manual",
        src=(
            'func a(s) -> str: [ <~ "a:" + str.lower(s) ]\n'
            'func b(s) -> str: [ <~ "b:" + str.upper(s) ]\n'
            'func called(s) -> str: [\n'
            '    <~ b(s) + "|" + a(s) + "|" + b(s)\n'
            ']\n'
            'func manual(s) -> str: [\n'
            '    <~ "b:" + str.upper(s) + "|" + "a:" + str.lower(s) + "|" + "b:" + str.upper(s)\n'
            ']\n'
            'write(called("Ab"))\n'
            'write(manual("Ab"))\n'
        )),
    # ── Stage 5b: function-valued parameters / inline caches / letx alias ──
    dict(
        name="param_str_leaf_vs_manual",
        src=(
            'func shout(s) -> str: [\n'
            '    letx t: str.upper(s)\n'
            '    <~ t + "!"\n'
            ']\n'
            'func called(f, s) -> str: [\n'
            '    <~ f(s) + "?"\n'
            ']\n'
            'func manual(s) -> str: [\n'
            '    letx t: str.upper(s)\n'
            '    <~ t + "!" + "?"\n'
            ']\n'
            'write(called(shout, "hi"))\n'
            'write(manual("hi"))\n'
            'write(called(shout, "yo"))\n'
            'write(manual("yo"))\n'
        )),
    dict(
        name="param_two_identities_vs_manual",
        src=(
            'func shout(s) -> str: [\n'
            '    <~ str.upper(s) + "!"\n'
            ']\n'
            'func calm(s) -> str: [\n'
            '    <~ str.lower(s) + "."\n'
            ']\n'
            'func called(f, s) -> str: [\n'
            '    <~ f(s) + "?"\n'
            ']\n'
            'func manual_shout(s) -> str: [\n'
            '    <~ str.upper(s) + "!" + "?"\n'
            ']\n'
            'func manual_calm(s) -> str: [\n'
            '    <~ str.lower(s) + "." + "?"\n'
            ']\n'
            'write(called(shout, "Hi"))\n'
            'write(manual_shout("Hi"))\n'
            'write(called(calm, "Hi"))\n'
            'write(manual_calm("Hi"))\n'
            'write(called(shout, "Yo"))\n'
            'write(manual_shout("Yo"))\n'
        )),
    dict(
        name="alias_str_leaf_vs_manual",
        src=(
            'func shout(s) -> str: [\n'
            '    letx t: str.upper(s)\n'
            '    <~ t + "!"\n'
            ']\n'
            'func called(s) -> str: [\n'
            '    letx f: shout\n'
            '    <~ f(s) + "?"\n'
            ']\n'
            'func manual(s) -> str: [\n'
            '    letx t: str.upper(s)\n'
            '    <~ t + "!" + "?"\n'
            ']\n'
            'write(called("hi"))\n'
            'write(manual("hi"))\n'
            'write(called("yo"))\n'
            'write(manual("yo"))\n'
        )),
    dict(
        name="param_list_push_cow_vs_manual",
        src=(
            'func pushone(xs, tag) -> list: [\n'
            '    list.push(xs, tag)\n'
            '    <~ xs\n'
            ']\n'
            'func called(f, tag) -> str: [\n'
            '    letx base: str.split(tag, ",")\n'
            '    letx got: f(base, "z")\n'
            '    <~ str.join(base, ",") + "|" + str.join(got, ",")\n'
            ']\n'
            'func manual(tag) -> str: [\n'
            '    letx base: str.split(tag, ",")\n'
            '    letx got: base\n'
            '    list.push(got, "z")\n'
            '    <~ str.join(base, ",") + "|" + str.join(got, ",")\n'
            ']\n'
            'write(called(pushone, "a,b"))\n'
            'write(manual("a,b"))\n'
        )),
    dict(
        name="capture_read_alias_closure_vs_manual",
        src=(
            'func make(p) -> func: [\n'
            '    <~ func(s) -> str: [ <~ p + s ]\n'
            ']\n'
            'letx add7: make("7:")\n'
            'func called(s) -> str: [\n'
            '    letx f: add7\n'
            '    <~ f(s) + "!"\n'
            ']\n'
            'func manual(s) -> str: [ <~ "7:" + s + "!" ]\n'
            'write(called("hi"))\n'
            'write(manual("hi"))\n'
            'write(called("yo"))\n'
            'write(manual("yo"))\n'
        )),
    dict(
        name="capture_read_param_closure_vs_manual",
        src=(
            'func make(p) -> func: [\n'
            '    <~ func(s) -> str: [ <~ p + s ]\n'
            ']\n'
            'func called(f, s) -> str: [ <~ f(s) + "!" ]\n'
            'func manual(s) -> str: [ <~ "9:" + s + "!" ]\n'
            'letx add9: make("9:")\n'
            'write(called(add9, "hi"))\n'
            'write(manual("hi"))\n'
            'write(called(add9, "yo"))\n'
            'write(manual("yo"))\n'
        )),
    dict(
        name="capture_write_closure_vs_manual",
        src=(
            'func make_logger(pre) -> func: [\n'
            '    <~ func(x) -> str: [\n'
            '        pre = pre + x\n'
            '        <~ pre\n'
            '    ]\n'
            ']\n'
            'letx la: make_logger(">")\n'
            'letx lm: ">"\n'
            'func called(x) -> str: [\n'
            '    letx f: la\n'
            '    <~ f(x)\n'
            ']\n'
            'func manual(x) -> str: [\n'
            '    lm = lm + x\n'
            '    <~ lm\n'
            ']\n'
            'write(called("a"))\n'
            'write(manual("a"))\n'
            'write(called("b"))\n'
            'write(manual("b"))\n'
        )),
]


def run_case(binary, vmonly, sc, nlines):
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
    if len(lines) != nlines:
        det.append("expected %d lines, got %r" % (nlines, lines))
    else:
        for i in range(0, nlines, 2):
            if lines[i] != lines[i + 1]:
                det.append("metamorphic mismatch at line %d: %r != %r" %
                           (i, lines[i], lines[i + 1]))
    if sst is None or sst["native"] < 2 or sst["compiled"] < 2 or sst["deopt"]:
        det.append("not native enough / unexpected deopt: %r" % (sst,))
    return (not det), "\n".join(det), sst


def main():
    if len(sys.argv) < 3:
        print("usage: sjit_call_meta.py <bloomx> <vmonly> [name-filter]")
        return 2
    binary, vmonly = sys.argv[1], sys.argv[2]
    flt = sys.argv[3] if len(sys.argv) > 3 else None
    bad = 0
    ran = 0
    print("sjit_call_meta: metamorphic cases (called vs hand-inlined)")
    for sc in CASES:
        if flt and flt not in sc["name"]:
            continue
        ran += 1
        nlines = sc.get("nlines", sc["src"].count("write("))
        ok, detail, st = run_case(binary, vmonly, sc, nlines)
        if ok:
            print("PASS [%s] native=%d compiled=%d deopt=%d  (%d printed lines)" %
                  (sc["name"], st["native"], st["compiled"], st["deopt"], nlines))
        else:
            bad += 1
            print("FAIL [%s]\n%s\n--- source ---\n%s" %
                  (sc["name"], detail, sc["src"]))
    print("sjit_call_meta: %d cases, %d failures" % (ran, bad))
    return 1 if bad or ran == 0 else 0


if __name__ == "__main__":
    sys.exit(main())
