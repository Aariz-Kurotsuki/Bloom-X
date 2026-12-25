#!/usr/bin/env python3
"""sjit_block_corpus.py — Stage 6c top-level if/elif/else block corpus.

Every scenario runs on three engines (VM-only, JIT-only with BLOOMX_SJIT=0,
JIT+SJIT with BLOOMX_SJIT=1); stdout, stderr (stats line stripped) and exit
status must be byte-identical across all three.  Scenarios pin stats so the
check is never vacuous VM-vs-VM.

What Stage 6c is allowed to do (see docs/history/sjit/SJIT_STAGE6C_PROPOSAL.md):
  * a top-level `if/elif/else` (or bare `if`) that the JIT block runner
    declines gets ONE `OP_SJIT_BLOCK` site when the block shape is accepted;
  * the whole block runs natively with entry guards on every captured
    binding (scalar type + list/map container element type and tracked map
    exact key set), or nothing runs and the VM executes the ordinary if
    bytecode from the start -- no mid-block deopt;
  * written bindings are exported to their env slots on normal exit and on
    error (catch sees them, error message/line:col/rc unchanged);
  * `letx` inside a branch, loops, try/catch inside, closures, `return`,
    type changes, untracked containers and tracked-map key-set changes are
    declined to the VM;
  * a top-level `if` the JIT already owns stays with the JIT (SJIT entries=0).

Loops inside a top-level block are declined by shape (covered implicitly by
the decline rules); they are not emitted here so the corpus stays focused on
top-level `if/elif/else` blocks.

Usage: tools/sjit_block_corpus.py <bloomx> <vmonly> [name-filter]
"""
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from sjit_cow_corpus import run_scenario


SCENARIOS = [
    # ── native top-level blocks ──────────────────────────────────────────
    dict(
        name="block_str_list_map_native",
        src=(
            'letx s: "ab"\n'
            'letx xs: /["q"]\n'
            'letx m: #{"a": 1}\n'
            'letx n: 0\n'
            'if str.len(s) == 2: [\n'
            '    s = str.upper(s) + "!"\n'
            '    list.push(xs, s)\n'
            '    m["a"] = m["a"] + 2\n'
            '    n = n + 1\n'
            ']\n'
            'write(s)\n'
            'write(list.len(xs))\n'
            'write(m["a"])\n'
            'write(n)\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["AB!\n", "2\n", "3\n", "1\n"],
        desc="whole top-level if native: str concat, list.push, map update, int",
    ),
    dict(
        name="block_if_elif_else_native",
        src=(
            'letx s: "ab"\n'
            'if s == "zz": [\n'
            '    s = "no"\n'
            '] elif str.starts_with(s, "a"): [\n'
            '    s = str.lower(s) + "A"\n'
            '] else: [\n'
            '    s = "other"\n'
            ']\n'
            'write(s)\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["abA\n"],
        desc="elif branch taken and runs native",
    ),
    dict(
        name="block_else_branch_native",
        src=(
            'letx s: "zz"\n'
            'if s == "a": [\n'
            '    s = "one"\n'
            '] elif s == "b": [\n'
            '    s = "two"\n'
            '] else: [\n'
            '    s = str.upper(s) + "!"\n'
            ']\n'
            'write(s)\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["ZZ!\n"],
        desc="else branch taken and runs native",
    ),
    dict(
        name="block_nested_if_native",
        src=(
            'letx s: "a"\n'
            'if s == "a": [\n'
            '    if str.len(s) == 1: [\n'
            '        s = s + "b"\n'
            '    ] else: [\n'
            '        s = "x"\n'
            '    ]\n'
            ']\n'
            'write(s)\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["ab\n"],
        desc="nested if inside a native top-level block",
    ),
    dict(
        name="block_false_condition_else_native",
        src=(
            'letx s: "ab"\n'
            'if str.len(s) == 5: [\n'
            '    s = "no"\n'
            '] else: [\n'
            '    s = str.upper(s)\n'
            ']\n'
            'write(s)\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["AB\n"],
        desc="false condition takes else, still one native block",
    ),
    dict(
        name="block_index_assign_native",
        src=(
            'letx xs: /[1, 2, 3]\n'
            'if xs[0] == 1: [\n'
            '    xs[1] = xs[0] + 10\n'
            ']\n'
            'write(str.join(xs, ","))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["1,11,3\n"],
        desc="typed list index read/write inside a native block",
    ),
    dict(
        name="block_inlined_helper_native",
        src=(
            'func wrap(s) -> str: [\n'
            '    <~ "[" + s + "]"\n'
            ']\n'
            'letx s: "k"\n'
            'if s == "k": [\n'
            '    s = wrap(s) + "!"\n'
            ']\n'
            'write(s)\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["[k]!\n"],
        desc="direct call to a leaf function inlined inside the block",
    ),
    dict(
        name="block_cow_aliases_native",
        src=(
            'letx a: /[1, 2]\n'
            'letx b: a\n'
            'letx m: #{"x": 1, "y": 2}\n'
            'if list.len(a) == 2: [\n'
            '    list.push(b, 3)\n'
            '    list.sort(a)\n'
            '    m["x"] = m["x"] + m["y"]\n'
            ']\n'
            'write(str.join(a, ","))\n'
            'write(str.join(b, ","))\n'
            'write(m["x"])\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["1,2\n", "1,2,3\n", "3\n"],
        desc="COW list alias + map update inside a native block",
    ),
    # ── error path + write-back ──────────────────────────────────────────
    dict(
        name="block_error_uncaught_exact",
        src=(
            'letx xs: /[1]\n'
            'letx s: "z"\n'
            'if str.len(s) == 1: [\n'
            '    s = "q"\n'
            '    xs[5] = 1\n'
            ']\n'
            'write(s)\n'
        ),
        min_native=0, min_compiled=1, expect_rc=1,
        must_stderr=["list index out of range", "runtime:5:7"],
        forbid_stdout=["q"],
        desc="native block errors: message/line:col/rc unchanged, compiled once",
    ),
    dict(
        name="block_error_writeback_in_catch",
        src=(
            'letx xs: /[1]\n'
            'letx s: "z"\n'
            'try: [\n'
            '  if str.len(s) == 1: [\n'
            '    s = "q"\n'
            '    xs[5] = 1\n'
            '  ]\n'
            '] catch e: [\n'
            '  write("caught: " + str.from(e))\n'
            ']\n'
            'write(s)\n'
        ),
        min_native=0, min_compiled=1, expect_rc=0,
        must_stdout=["caught: list index out of range\n", "q\n"],
        desc="write-back on error: catch sees s='q' and the exact error text",
    ),
    # ── declines to VM (whole block from start) ──────────────────────────
    dict(
        name="block_decline_type_change",
        src=(
            'letx x: 1\n'
            'if x == 1: [ x = "one" ]\n'
            'write(x)\n'
        ),
        min_native=0, min_compiled=0, expect_rc=0,
        must_stdout=["one\n"],
        desc="captured binding changes type in block -> VM runs the block",
    ),
    dict(
        name="block_decline_map_keyset_change",
        src=(
            'letx m: #{"a": 1}\n'
            'if m["a"] == 1: [\n'
            '    m["b"] = 2\n'
            ']\n'
            'write(m["a"])\n'
        ),
        min_native=0, min_compiled=0, expect_rc=0,
        must_stdout=["1\n"],
        desc="tracked map gains a key in block -> entry/key-set guard declines",
    ),
    dict(
        name="block_decline_mixed_map",
        src=(
            'letx m: #{"a": 1, "b": "x"}\n'
            'if m["a"] == 1: [\n'
            '    m["a"] = 2\n'
            ']\n'
            'write(m["a"])\n'
        ),
        min_native=0, min_compiled=0, expect_rc=0,
        must_stdout=["2\n"],
        desc="mixed-element map container guard declines",
    ),
    dict(
        name="block_decline_mixed_list",
        src=(
            'letx xs: /[1, "a"]\n'
            'if list.len(xs) == 2: [\n'
            '    list.push(xs, 1)\n'
            ']\n'
            'write(list.len(xs))\n'
        ),
        min_native=0, min_compiled=0, expect_rc=0,
        must_stdout=["3\n"],
        desc="mixed-element list container guard declines",
    ),
    dict(
        name="block_decline_letx_in_branch",
        src=(
            'letx s: "a"\n'
            'if s == "a": [\n'
            '    letx t: 1\n'
            '    s = str.upper(s)\n'
            ']\n'
            'write(s)\n'
        ),
        min_native=0, min_compiled=0, expect_rc=0,
        must_stdout=["A\n"],
        desc="letx inside a branch: shape declines before any site is created",
    ),
    dict(
        name="block_decline_try_inside",
        src=(
            'letx s: "a"\n'
            'if s == "a": [\n'
            '    try: [ s = "b" ] catch e: [ s = "c" ]\n'
            ']\n'
            'write(s)\n'
        ),
        min_native=0, min_compiled=0, expect_rc=0,
        must_stdout=["b\n"],
        desc="try/catch inside the block declines",
    ),
    dict(
        name="block_decline_call_in_branch",
        src=(
            'letx s: "a"\n'
            'if s == "a": [\n'
            '    write("side")\n'
            '    s = "b"\n'
            ']\n'
            'write(s)\n'
        ),
        min_native=0, min_compiled=0, expect_rc=0,
        must_stdout=["side\n", "b\n"],
        desc="VM builtin call inside the block declines to the VM",
    ),
    dict(
        name="block_decline_recursive_call",
        src=(
            'func r(n) -> int: [\n'
            '    if n <| 1: [\n'
            '        <~ 0\n'
            '    ]\n'
            '    <~ n + r(n - 1)\n'
            ']\n'
            'letx s: "a"\n'
            'if s == "a": [\n'
            '    write(r(3))\n'
            ']\n'
        ),
        min_native=0, min_compiled=0, expect_rc=0,
        must_stdout=["6\n"],
        desc="non-inlinable call (VM write + recursive r) declines",
    ),
    # ── Polish 2: short-circuit and/or in top-level block conditions ─────
    dict(
        name="block_logic_and_or_native",
        src=(
            'letx s: "ab"\n'
            'letx x: 5\n'
            'letx n: 0\n'
            'if (x |> 0 and x <| 9) or x == 20: [\n'
            '    s = str.upper(s) + "!"\n'
            '    n = n + 1\n'
            ']\n'
            'if (x == 4 and x |> 0) or x == 9: [\n'
            '    n = n + 100\n'
            ']\n'
            'write(s)\n'
            'write(n)\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["AB!\n", "1\n"],
        desc="Polish 2: and/or condition in a native top-level block (second int-only if stays with the JIT)",
    ),
    dict(
        name="block_logic_short_circuit_native",
        src=(
            'letx xs: /[5]\n'
            'letx s: "ab"\n'
            'letx n: 0\n'
            'if len(xs) |> 0 or xs[5] == 1: [\n'
            '    s = str.upper(s) + "!"\n'
            '    n = n + 1\n'
            ']\n'
            'if len(xs) == 0 and xs[5] == 1: [\n'
            '    n = n + 100\n'
            ']\n'
            'write(s)\n'
            'write(n)\n'
        ),
        min_native=2, min_compiled=2, expect_rc=0,
        must_stdout=["AB!\n", "1\n"],
        desc="Polish 2: native block short-circuit skips the out-of-range RHS",
    ),
    # ── JIT order unchanged ──────────────────────────────────────────────
    dict(
        name="block_jit_subset_unchanged",
        src=(
            'letx a: 1\n'
            'letx b: 2\n'
            'if a <| b: [ b = a + 5 ] else: [ a = 9 ]\n'
            'write(a)\n'
            'write(b)\n'
        ),
        min_native=0, min_compiled=0, expect_rc=0,
        must_stdout=["1\n", "6\n"],
        desc="top-level if in the JIT subset stays with the JIT (SJIT entries=0)",
    ),
    dict(
        name="block_p5_builtins_native",
        src=(
            'letx s: "one two two"\n'
            'letx xs: /[1, 2, 3]\n'
            'letx m: #{}\n'
            'if str.len(s) == 11: [\n'
            '    s = str.replace(s, "two", "2")\n'
            '    xs = list.slice(xs, 0, 2)\n'
            '    list.push(xs, 9)\n'
            '    m["n"] = list.len(xs)\n'
            ']\n'
            'write(s)\n'
            'write(list.len(xs))\n'
            'write(map.get(m, "n"))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["one 2 2\n", "3\n", "3\n"],
        desc="Polish 5: native block with str.replace, list.slice and list.push",
    ),
]


def main():
    if len(sys.argv) < 3:
        print("usage: sjit_block_corpus.py <bloomx> <vmonly> [name-filter]")
        return 2
    binary, vmonly = sys.argv[1], sys.argv[2]
    flt = sys.argv[3] if len(sys.argv) > 3 else None
    bad = 0
    names = set()
    ran = 0
    for sc in SCENARIOS:
        if sc["name"] in names:
            print("FAIL: duplicate scenario name %s" % sc["name"])
            return 1
        names.add(sc["name"])
        if flt and flt not in sc["name"]:
            continue
        ran += 1
        ok, detail, st = run_scenario(binary, vmonly, sc)
        if ok and st is not None:
            if sc["name"].startswith("block_jit_subset") and st["entries"] != 0:
                ok = False
                detail = "SJIT entries=%d for a JIT-owned block (must be 0)" % st["entries"]
            if "expect_entries" in sc and st["entries"] != sc["expect_entries"]:
                ok = False
                detail = "entries=%d expected %d" % (st["entries"], sc["expect_entries"])
        if not ok:
            bad += 1
            print("FAIL [block] %s\n%s" % (sc["name"], detail))
        else:
            print("PASS [block] %-42s native=%d compiled=%d deopt=%d declined=%d  (%s)" %
                  (sc["name"], st["native"], st["compiled"], st["deopt"],
                   st["declined"], sc.get("desc", "")))
    print("sjit_block_corpus: %d scenarios, %d failures, 3-way byte-identical required" %
          (ran, bad))
    return 1 if bad or ran == 0 else 0


if __name__ == "__main__":
    sys.exit(main())
