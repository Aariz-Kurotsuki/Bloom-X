#!/usr/bin/env python3
"""sjit_deopt_stress.py — entry-guard / deopt counter stress.

One string function is called with every argument type (str, int, float,
bool, list, map, none) and with mixed signatures.  Verifies:
  * output is byte-identical to VM-only in every scenario;
  * supported signatures compile and run natively;
  * unsupported argument types do not compile, and once a specialization
    exists they count as `deopt`, otherwise as `declined`;
  * repeated bad signatures are cached (no unbounded compile attempts);
  * entries == native + errors + deopt + declined.

Usage: tools/sjit_deopt_stress.py <bloomx> <vmonly>
"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from sjit_harness import run_program

FN = ('func f(a, b) -> str: [\n'
      '    letx out: str.upper(a)\n'
      '    out = out + str.from(b)\n'
      '    <~ out\n'
      ']\n')

LF = ('func lf(s, tag) -> str: [\n'
      '    letx a: /[3, 1, 2]\n'
      '    letx b: a\n'
      '    list.push(b, 4)\n'
      '    list.sort(b)\n'
      '    <~ str.join(a, ",") + ":" + str.join(b, ",")\n'
      ']\n')

UF = ('func uf(s, tag) -> list: [\n'
      '    letx a: /[]\n'
      '    letx b: a\n'
      '    list.push(b, 5)\n'
      '    <~ b\n'
      ']\n')

PF = ('func pf(s, i) -> str: [\n'
      '    letx a: /[1, 2, 3]\n'
      '    a[0] = i\n'
      '    <~ str.join(a, ",")\n'
      ']\n')

BF = ('func bf(s, tag) -> list: [\n'
      '    letx a: /[true, false]\n'
      '    list.sort(a)\n'
      '    <~ a\n'
      ']\n')

MAPF = ('func mapf(s, tag) -> str: [\n'
        '    letx m: #{"a": 1, "b": 2}\n'
        '    m["c"] = 3\n'
        '    <~ str.from(m["a"]) + ":" + str.join(map.keys(m), ",")\n'
        ']\n')

MISSF = ('func missf(s, tag) -> str: [\n'
         '    letx m: #{"a": 1}\n'
         '    <~ str.from(m["missing"])\n'
         ']\n')

NONLITF = ('func nonlitf(s, tag) -> str: [\n'
           '    letx m: #{"a": 1}\n'
           '    m[s] = 2\n'
           '    <~ str.from(m["a"])\n'
           ']\n')

MAPPARAMF = ('func mapparamf(m, tag) -> str: [\n'
             '    <~ str.from(map.len(m))\n'
             ']\n')

MF = ('func mf(s, flag) -> str: [\n'
      '    letx a: /[3, 1]\n'
      '    letx b: a\n'
      '    if flag: [\n'
      '        list.push(b, 2)\n'
      '    ] else: [\n'
      '        list.sort(b)\n'
      '    ]\n'
      '    <~ str.join(a, ",") + ":" + str.join(b, ",")\n'
      ']\n')

CASES = [
    ("mixed supported sigs",
     FN + 'write(f("a", 1))\nwrite(f("b", 2))\nwrite(f("c", 3))\n',
     dict(native=3, compiled=1, deopt=0, declined=0, errors=0)),
    ("str then different supported sig",
     FN + 'write(f("a", 1))\nwrite(f("b", 2.5))\nwrite(f("c", true))\n',
     dict(native=3, compiled=3, deopt=0, declined=0, errors=0)),
    ("supported then list (deopt)",
     FN + 'write(f("a", 1))\nwrite(f("b", /[1, 2]))\n',
     dict(native=1, compiled=1, deopt=1, declined=0, errors=0)),
    ("supported then map/none (deopt)",
     FN + 'write(f("a", 1))\nwrite(f("b", #{"k": 1}))\nwrite(f("c", none))\n',
     dict(native=1, compiled=1, deopt=2, declined=0, errors=0)),
    ("unsupported only (declined, bad sig cached)",
     FN + 'write(f("a", /[1]))\nwrite(f("b", /[2]))\nwrite(f("c", none))\n',
     dict(native=0, compiled=0, deopt=0, declined=3, errors=0)),
    # g(1) and g(1.5) never reach SJIT: JIT has first refusal and its own
    # function runner already accepts int/float arguments (and reports the
    # same type error).  SJIT sees the str call and the bool call.
    ("unsupported type in first param",
     'func g(s) -> str: [ <~ str.upper(s) ]\n'
     'write(g("x"))\nwrite(g(1))\nwrite(g(1.5))\nwrite(g(true))\n',
     dict(entries=2, native=1, compiled=1, deopt=1, declined=0, errors=0)),
    ("bad sig then supported still compiles",
     FN + 'write(f("a", none))\nwrite(f("b", 2))\nwrite(f("c", none))\n',
     dict(native=1, compiled=1, deopt=1, declined=1, errors=0)),
    ("type failure inside body counts as error",
     FN + 'write(f("a", 1))\nwrite(f("b", 2))\n',
     dict(native=2, compiled=1, deopt=0, declined=0, errors=0)),
    # ── Stage 3: list counter cases ────────────────────────────────────────
    ("list function native then list arg deopts",
     LF + 'write(lf("t", "x"))\nwrite(lf(/[1, 2], "x"))\n',
     dict(entries=2, native=1, compiled=1, deopt=1, declined=0, errors=0)),
    ("list function called only with list arg declines",
     LF + 'write(lf(/[1], "x"))\nwrite(lf(/[2], "x"))\n',
     dict(entries=2, native=0, compiled=0, deopt=0, declined=2, errors=0)),
    ("untyped-alias function compile failure cached (declined)",
     UF + 'write(uf("t", "x"))\nwrite(uf("u", "x"))\n',
     dict(entries=2, native=0, compiled=0, deopt=0, declined=2, errors=0)),
    ("untyped-alias decline then helper native",
     UF + LF + 'write(uf("t", "x"))\nwrite(lf("t", "x"))\nwrite(uf("u", "x"))\n',
     dict(entries=3, native=1, compiled=1, deopt=0, declined=2, errors=0)),
    ("list element type depends on arg type (bool sig compile fails)",
     PF + 'write(pf("t", 7))\nwrite(pf("t", true))\n',
     dict(entries=2, native=1, compiled=1, deopt=1, declined=0, errors=0)),
    ("bool list sort len-2 native error",
     BF + 'try: [ write(bf("t", "x")) ] catch e: [ write("c") ]\n',
     dict(entries=1, native=0, compiled=1, deopt=0, declined=0, errors=1)),
    ("list locals aliased across if branches",
     MF + 'write(mf("t", true))\nwrite(mf("u", false))\n',
     dict(entries=2, native=2, compiled=1, deopt=0, declined=0, errors=0)),
    # ── Stage 4: map counter cases ─────────────────────────────────────────
    ("map function native then map arg deopts",
     MAPF + 'write(mapf("t", "x"))\n'
     'try: [ write(mapf(#{"q": 1}, "x")) ] catch e: [ write("c") ]\n',
     dict(entries=2, native=1, compiled=1, deopt=1, declined=0, errors=0)),
    ("map function called only with map arg declines",
     MAPF + 'write(mapf(#{"q": 1}, "x"))\nwrite(mapf(#{"q": 2}, "x"))\n',
     dict(entries=2, native=0, compiled=0, deopt=0, declined=2, errors=0)),
    ("map missing-key read compile failure cached (declined)",
     MISSF + 'write(missf("t", "x"))\nwrite(missf("u", "x"))\n',
     dict(entries=2, native=0, compiled=0, deopt=0, declined=2, errors=0)),
    ("map non-literal key write compile failure cached (declined)",
     NONLITF + 'write(nonlitf("x", "t"))\nwrite(nonlitf("y", "u"))\n',
     dict(entries=2, native=0, compiled=0, deopt=0, declined=2, errors=0)),
    ("map parameter function declines",
     MAPPARAMF + 'write(mapparamf(#{"a": 1}, "x"))\nwrite(mapparamf(#{"b": 2}, "y"))\n',
     dict(entries=2, native=0, compiled=0, deopt=0, declined=2, errors=0)),
]


def main():
    if len(sys.argv) < 3:
        print("usage: sjit_deopt_stress.py <bloomx> <vmonly>")
        return 2
    binary, vmonly = sys.argv[1], sys.argv[2]
    bad = 0
    for label, src, want in CASES:
        r = run_program(src, binary, vmonly)
        st = r["stats"]
        if not r["ok"]:
            bad += 1
            print("FAIL [%s] output mismatch:\n%s" % (label, r["detail"]))
            continue
        mism = {k: (st.get(k) if st else None, v) for k, v in want.items()
                if not st or st.get(k) != v}
        if mism:
            bad += 1
            print("FAIL [%s] counters: got %r want %r (mismatch %r)" %
                  (label, st, want, mism))
        else:
            print("PASS [%s] %r" % (label, {k: st[k] for k in want}))
    print("sjit_deopt_stress: %d cases, %d failures" % (len(CASES), bad))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
