#!/usr/bin/env python3
"""sjit_map_cow_corpus.py — Stage 4 map COW-alias / semantics corpus.

Its own gate line (SJIT Stage 4), reviewed separately from the list corpus.
Every scenario runs on three engines — VM-only, JIT-only (BLOOMX_SJIT=0) and
JIT+SJIT (BLOOMX_SJIT=1) — and stdout, stderr (stats line stripped) and exit
status must be byte-identical across all three.  Functions return a str trace
so a COW bug that silently mutates a shared map shows up as a value mismatch,
not just a crash.

Every listed VM map quirk is pinned as its own permanent, named entry
(Master's Stage 4 Q4, no exceptions):
  * quirk_map_missing_key_read_returns_none
      m["missing"] and map.get(m, "missing") return none (the native compiler
      proves key presence statically and declines these reads to the VM).
  * quirk_map_int_key_reads_position_and_error_wording
      m[0] reads the key at position 0; an out-of-range integer reads with the
      exact text "map index out of range (map keys are strings; an integer
      reads the key at that position)" (checked verbatim, caught + uncaught).
  * quirk_map_duplicate_key_keeps_first_position
      map literals with a repeated key overwrite the value but keep the first
      insertion position; rewriting an existing key keeps its position, while
      delete + re-add moves the key to the end.
  * quirk_map_del_missing_key_noop_no_cow_split
      map.del(m, "missing") is a no-op and does not COW-split a shared map
      (pinned through alias visibility + subsequent split semantics).
  * quirk_map_merge_ordering_deferred
      map.merge ordering (b keys overwrite and move to the end) as the VM
      produces it; Stage 4 defers map.merge from codegen, so the function
      declines to the VM and the ordering stays pinned.

Each scenario asserts stats `native>0` (never vacuously VM-vs-VM) and, where
the body is expected to compile, `compiled>0`.  Scenarios whose main function
is deliberately declined call a small native helper so parity still covers
native execution.

Usage: tools/sjit_map_cow_corpus.py <bloomx> <vmonly> [name-filter]
"""
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from sjit_cow_corpus import run_scenario

ROOT = os.path.dirname(HERE)                      # bloomx/

# Tiny always-native helper (map literal + read + write + del), used by
# scenarios whose main body deliberately declines.
HELPER = ('func helper(tag) -> str: [\n'
          '    letx h: #{"a": 1, "b": 2}\n'
          '    letx g: h\n'
          '    g["c"] = 3\n'
          '    map.del(h, "a")\n'
          '    <~ str.join(map.keys(h), ",") + ":" + str.join(map.keys(g), ",") '
          '+ ":" + str.from(g["b"])\n'
          ']\n')


def helper_call():
    return 'write(helper("h"))\n'


# Trace helpers: functions return a str trace (write() inside a function body
# is not part of the Stage 4 subset), joining map keys after every step.
def T(exprs, sep=' | '):
    parts = ' + "%s" + ' % sep
    return '    out = out + %s + "\\n"\n' % parts.join(exprs)


def J(var, sep=','):
    return 'str.join(map.keys(%s), "%s")' % (var, sep)


SCENARIOS = [
    # ── the five named VM-quirk entries (Stage 4 Q4) ───────────────────────
    dict(
        name="quirk_map_missing_key_read_returns_none",
        src=HELPER + (
            'func work(tag) -> str: [\n'
            '    letx m: #{"a": 1}\n'
            '    <~ str.from(m["missing"]) + ":" + str.from(map.get(m, "zz")) '
            '+ ":" + str.from(map.has(m, "missing")) + ":" + str.from(len(m))\n'
            ']\n'
            + helper_call() +
            'write(work("t"))\n'
            'write(work("u"))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["b:a,b,c:2\n", "none:none:false:1\n"],
        desc="quirk: missing-key m[k] and map.get(m,k) return none",
    ),
    dict(
        name="quirk_map_int_key_reads_position_and_error_wording",
        src=HELPER + (
            'func work(i, tag) -> str: [\n'
            '    letx m: #{"a": 1, "b": 2}\n'
            '    <~ m[i]\n'
            ']\n'
            + helper_call() +
            'write(work(0, "t"))\n'
            'write(work(1, "t"))\n'
            'try: [ write(work(2, "t")) ] catch e: '
            '[ write("c: " + str.from(e)) ]\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["b:a,b,c:2\n", "a\n", "b\n",
                     "c: map index out of range (map keys are strings; an "
                     "integer reads the key at that position)\n"],
        forbid_stdout=["c: map index out of range\n",
                       "c: map key must be a string\n"],
        desc="quirk: integer key reads position; exact out-of-range wording",
    ),
    dict(
        name="quirk_map_int_key_error_wording_uncaught",
        src=HELPER + (
            'func work(i, tag) -> str: [\n'
            '    letx m: #{"a": 1}\n'
            '    <~ m[i]\n'
            ']\n'
            + helper_call() +
            'write(work(0, "t"))\n'
            'write(work(3, "t"))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=1,
        must_stdout=["b:a,b,c:2\n", "a\n"],
        must_stderr=["map index out of range (map keys are strings; an "
                     "integer reads the key at that position)"],
        forbid_stderr=["map index out of range\n"],
        desc="quirk: integer-key OOR wording on the uncaught path",
    ),
    dict(
        name="quirk_map_duplicate_key_keeps_first_position",
        src=(
            'func work(tag) -> str: [\n'
            '    letx m: #{"a": 1, "b": 2, "a": 3}\n'
            '    letx out: ""\n'
            + T(['str.from(m["a"])', J('m')]) +
            '    m["b"] = 9\n'
            + T(['str.from(m["b"])', J('m')]) +
            '    map.del(m, "a")\n'
            '    m["a"] = 5\n'
            + T(['str.from(m["a"])', J('m')]) +
            '    <~ out\n'
            ']\n'
            'write(work("t"))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["3 | a,b\n", "9 | a,b\n", "5 | b,a\n"],
        desc="quirk: duplicate literal overwrites keeps first position; "
             "rewrite keeps position; del+add moves to end",
    ),
    dict(
        name="quirk_map_del_missing_key_noop_no_cow_split",
        src=(
            'func work(tag) -> str: [\n'
            '    letx m: #{"a": 1, "b": 2}\n'
            '    letx n: m\n'
            '    letx out: ""\n'
            '    map.del(n, "zz")\n'
            + T([J('m'), J('n'), 'str.from(map.len(m))', 'str.from(map.len(n))',
                 'str.from(map.has(m, "zz"))']) +
            '    n["c"] = 3\n'
            + T([J('m'), J('n')]) +
            '    map.del(n, "a")\n'
            '    map.del(n, "a")\n'
            + T([J('m'), J('n'), 'str.from(n["b"])']) +
            '    <~ out\n'
            ']\n'
            'write(work("t"))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=[
            "a,b | a,b | 2 | 2 | false\n",
            "a,b | a,b,c\n",
            "a,b | b,c | 2\n",
        ],
        desc="quirk: map.del on missing key is a no-op (no COW split); "
             "repeated del of removed key also no-op",
    ),
    dict(
        name="quirk_map_merge_ordering_deferred",
        src=HELPER + (
            'func work(tag) -> str: [\n'
            '    letx a: #{"y": 1, "x": 2}\n'
            '    letx b: #{"y": 9, "w": 3}\n'
            '    letx r: map.merge(a, b)\n'
            '    <~ str.join(map.keys(r), ",") + ":" + str.from(r["y"]) '
            '+ ":" + str.join(map.keys(a), ",") + ":" + str.join(map.keys(b), ",")\n'
            ']\n'
            + helper_call() +
            'write(work("t"))\n'
            'func same(s, t) -> str: [\n'
            '    letx a: #{"y": 1, "x": 2}\n'
            '    letx b: #{"y": 9, "w": 3}\n'
            '    <~ str.join(map.keys(map.merge(a, b)), ",")\n'
            ']\n'
            'write(same("t", "u"))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["x,y,w:9:y,x:y,w\n", "x,y,w\n"],
        desc="quirk: map.merge ordering (b conflict moves to end) pinned; "
             "map.merge is deferred so the function declines to VM",
    ),
    # ── COW aliasing ───────────────────────────────────────────────────────
    dict(
        name="map_alias_write_and_delete_split",
        src=(
            'func work(tag) -> str: [\n'
            '    letx out: ""\n'
            '    letx m: #{"a": 1, "b": 2, "c": 3}\n'
            '    letx n: m\n'
            '    n["d"] = 4\n'
            + T([J('m'), J('n')]) +
            '    map.del(n, "b")\n'
            + T([J('m'), J('n')]) +
            '    n["a"] = 10\n'
            '    m["e"] = 5\n'
            + T([J('m'), J('n')]) +
            '    <~ out\n'
            ']\n'
            'write(work("t"))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=[
            "a,b,c | a,b,c,d\n",
            "a,b,c | a,c,d\n",
            "a,b,c,e | a,c,d\n",
        ],
        desc="alias: write/del on one side splits, other side unchanged",
    ),
    dict(
        name="map_alias_three_way_trace",
        src=(
            'func work(tag) -> str: [\n'
            '    letx out: ""\n'
            '    letx a: #{"k": 1, "m": 2}\n'
            '    letx b: a\n'
            '    letx c: b\n'
            '    b["n"] = 3\n'
            + T([J('a'), J('b'), J('c')]) +
            '    map.del(c, "k")\n'
            '    c["z"] = 9\n'
            + T([J('a'), J('b'), J('c'), 'str.from(map.len(a))']) +
            '    <~ out\n'
            ']\n'
            'write(work("t"))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=[
            "k,m | k,m,n | k,m\n",
            "k,m | k,m,n | m,z | 2\n",
        ],
        desc="alias: three-way copy-on-write splits independently",
    ),
    dict(
        name="map_alias_return_and_vm_mutation",
        src=(
            'func build(tag) -> map: [\n'
            '    letx m: #{"a": 1, "b": 2}\n'
            '    letx n: m\n'
            '    n["c"] = 3\n'
            '    <~ n\n'
            ']\n'
            'letx r: build("t")\n'
            'r["d"] = 4\n'
            'map.del(r, "a")\n'
            'write(str.join(map.keys(r), ","))\n'
            'write(str.join(map.vals(r), ","))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["b,c,d\n", "2,3,4\n"],
        desc="returned map mutated by VM caller after alias inside body",
    ),
    dict(
        name="map_branch_join_keys_trace",
        src=(
            'func work(flag, tag) -> str: [\n'
            '    letx m: #{"a": 1, "b": 2}\n'
            '    if flag: [\n'
            '        m["c"] = 3\n'
            '    ] elif tag == "no": [\n'
            '        map.del(m, "a")\n'
            '    ] else: [\n'
            '        m["b"] = 20\n'
            '        m["d"] = 4\n'
            '    ]\n'
            '    <~ str.join(map.keys(m), ",") + ":" + str.from(m["b"]) '
            '+ ":" + str.from(len(m))\n'
            ']\n'
            'write(work(true, "t"))\n'
            'write(work(false, "no"))\n'
            'write(work(false, "t"))\n'
        ),
        min_native=3, min_compiled=1, expect_rc=0,
        must_stdout=["a,b,c:2:3\n", "b:2:1\n", "a,b,d:20:3\n"],
        desc="if/elif/else joins keep key tracking / COW aliases accurate",
    ),
    dict(
        name="map_values_str_bool_float_none_trace",
        src=(
            'func strs(tag) -> str: [\n'
            '    letx m: #{"a": "x", "b": "y"}\n'
            '    letx out: ""\n'
            '    m["c"] = "z"\n'
            '    map.del(m, "b")\n'
            + T(['m["a"] + m["c"]', J('m')]) +
            '    m["a"] = "q"\n'
            + T(['m["a"]', 'str.join(map.vals(m), "-")']) +
            '    <~ out\n'
            ']\n'
            'func bools(tag) -> str: [\n'
            '    letx m: #{"t": true, "f": false}\n'
            '    m["g"] = 1 |> 0\n'
            '    <~ str.from(m["t"]) + str.from(m["f"]) + str.from(m["g"]) '
            '+ str.join(map.vals(m), ",")\n'
            ']\n'
            'func floats(tag) -> str: [\n'
            '    letx m: #{"x": 1.5, "y": 2.25}\n'
            '    m["z"] = 3.75\n'
            '    <~ str.from(m["z"]) + ":" + str.from(m["x"])\n'
            ']\n'
            'func nones(tag) -> str: [\n'
            '    letx m: #{"a": none}\n'
            '    m["b"] = none\n'
            '    letx vs: map.vals(m)\n'
            '    <~ str.from(map.has(m, "a")) + str.from(len(vs)) + "!"\n'
            ']\n'
            'write(strs("t"))\n'
            'write(bools("t"))\n'
            'write(floats("t"))\n'
            'write(nones("t"))\n'
        ),
        min_native=4, min_compiled=4, expect_rc=0,
        must_stdout=["xz | a,c\nq | q-z\n", "truefalsetrue" + "true,false,true\n",
                     "3.75:1.5\n", "true2!\n"],
        desc="map scalar value types: str/bool/float/none values and map.vals",
    ),
    dict(
        name="map_keys_vals_and_get_after_alias",
        src=(
            'func work(tag) -> str: [\n'
            '    letx out: ""\n'
            '    letx m: #{"a": 1, "b": 2}\n'
            '    letx n: m\n'
            '    n["c"] = 3\n'
            + T([J('m'), J('n'), 'str.from(m["a"])', 'str.from(n["c"])',
                 'str.from(map.get(n, "b"))', 'str.from(map.has(m, "c"))',
                 'str.from(map.has(n, "c"))']) +
            '    <~ out\n'
            ']\n'
            'write(work("t"))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["a,b | a,b,c | 1 | 3 | 2 | false | true\n"],
        desc="definite-key reads and map.has/get survive an alias split",
    ),
    dict(
        name="map_dup_literal_and_empty_first_write",
        src=(
            'func work(tag) -> str: [\n'
            '    letx a: #{"k": 1, "j": 2, "k": 3}\n'
            '    letx b: #{}\n'
            '    b["x"] = "y"\n'
            '    <~ str.from(a["k"]) + ":" + str.join(map.keys(a), ",") '
            '+ ":" + b["x"] + ":" + str.from(map.len(b))\n'
            ']\n'
            'write(work("t"))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["3:k,j:y:1\n"],
        desc="duplicate literal keys and fresh empty map fixed by first write",
    ),
    # ── deliberate declines -> VM (native helper still exercises SJIT) ─────
    dict(
        name="map_decline_one_sided_branch_read",
        src=HELPER + (
            'func work(flag, tag) -> int: [\n'
            '    letx m: #{"a": 1}\n'
            '    if flag: [\n'
            '        m["c"] = 3\n'
            '    ]\n'
            '    <~ m["c"]\n'
            ']\n'
            + helper_call() +
            'write(work(true, "t"))\n'
            'write(work(false, "t"))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["b:a,b,c:2\n", "3\n", "none\n"],
        desc="key added in only one branch is not definite -> read declines",
    ),
    dict(
        name="map_decline_nonliteral_key_write",
        src=HELPER + (
            'func work(k, tag) -> int: [\n'
            '    letx m: #{"a": 1}\n'
            '    m[k] = 5\n'
            '    <~ m[k] + m["a"]\n'
            ']\n'
            + helper_call() +
            'write(work("a", "t"))\n'
            'write(work("q", "t"))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["b:a,b,c:2\n", "6\n", "6\n"],
        desc="non-literal key write untracks the map -> reads decline to VM",
    ),
    dict(
        name="map_decline_del_then_read",
        src=HELPER + (
            'func work(tag) -> str: [\n'
            '    letx m: #{"a": 1, "b": 2}\n'
            '    map.del(m, "a")\n'
            '    <~ str.from(m["a"]) + ":" + str.join(map.keys(m), ",")\n'
            ']\n'
            + helper_call() +
            'write(work("t"))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["b:a,b,c:2\n", "none:b\n"],
        desc="read after map.del of that literal key declines -> VM none",
    ),
    dict(
        name="map_decline_locked_empty_alias",
        src=HELPER + (
            'func work(tag) -> str: [\n'
            '    letx a: #{}\n'
            '    letx b: a\n'
            '    a["k"] = 1\n'
            '    <~ str.from(a["k"]) + ":" + str.from(map.len(b))\n'
            ']\n'
            + helper_call() +
            'write(work("t"))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["b:a,b,c:2\n", "1:0\n"],
        desc="empty map aliased then fixed in place declines -> VM (lock)",
    ),
    dict(
        name="map_decline_nested_and_mixed_literals",
        src=HELPER + (
            'func nested(tag) -> str: [\n'
            '    letx m: #{"a": #{"b": 1}}\n'
            '    <~ str.from(m["a"]["b"])\n'
            ']\n'
            'func mixed(tag) -> str: [\n'
            '    letx m: #{"a": 1, "b": "x"}\n'
            '    <~ str.from(m["a"]) + m["b"]\n'
            ']\n'
            + helper_call() +
            'write(nested("t"))\n'
            'write(mixed("t"))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["b:a,b,c:2\n", "1\n", "1x\n"],
        desc="nested/mixed map literals are outside Stage 4 -> VM",
    ),
    dict(
        name="map_decline_param_and_nonstr_key",
        src=HELPER + (
            'func pm(m, tag) -> int: [ <~ m["a"] ]\n'
            'func nk(tag) -> int: [\n'
            '    letx m: #{"a": 1}\n'
            '    m[0] = 2\n'
            '    <~ map.len(m)\n'
            ']\n'
            + helper_call() +
            'write(pm(#{"a": 7}, "t"))\n'
            'try: [ write(nk("t")) ] catch e: [ write("e:" + str.from(e)) ]\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["b:a,b,c:2\n", "7\n", "e:map key must be a string\n"],
        desc="map params and non-string map writes decline to VM",
    ),
    dict(
        name="map_decline_missing_get_both_forms",
        src=HELPER + (
            'func work(tag) -> str: [\n'
            '    letx m: #{"a": 1}\n'
            '    <~ str.from(map.get(m, "zz")) + ":" + str.from(m["a"])\n'
            ']\n'
            + helper_call() +
            'write(work("t"))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["b:a,b,c:2\n", "none:1\n"],
        desc="map.get with a missing literal key declines to VM (returns none)",
    ),
    # ── compile-time literal templates (optimisation pass): a literal map is
    #    built once per compiled spec and cloned by refcount per call, so a
    #    mutation in one call must never be visible in the next, and an alias
    #    must still copy-on-write away from the literal.
    dict(
        name="map_template_literal_mutation_isolated",
        src=(
            'func work(tag) -> str: [\n'
            '    letx m: #{"a": 1, "b": 2, "c": 3}\n'
            '    m["a"] = 9\n'
            '    map.del(m, "b")\n'
            '    m["d"] = 4\n'
            '    <~ str.join(map.keys(m), ",") + ":" + str.from(map.len(m)) '
            '+ ":" + str.from(m["a"]) + ":" + str.from(map.has(m, "b"))\n'
            ']\n'
            'write(work("t"))\n'
            'write(work("u"))\n'
            'write(work("v"))\n'
        ),
        min_native=3, min_compiled=1, expect_rc=0,
        must_stdout=["a,c,d:3:9:false\n"] * 3,
        desc="template literal map: each call starts from an unmutated map",
    ),
    dict(
        name="map_template_alias_cow_split",
        src=(
            'func work(tag) -> str: [\n'
            '    letx a: #{"x": 1, "y": 2}\n'
            '    letx b: a\n'
            '    b["x"] = 7\n'
            '    map.del(a, "y")\n'
            '    <~ str.join(map.keys(a), ",") + ":" + str.from(a["x"]) '
            '+ "|" + str.join(map.keys(b), ",") + ":" + str.from(b["x"]) '
            '+ ":" + str.from(b["y"])\n'
            ']\n'
            'write(work("t"))\n'
            'write(work("u"))\n'
        ),
        min_native=2, min_compiled=1, expect_rc=0,
        must_stdout=["x:1|x,y:7:2\n"] * 2,
        desc="template literal map: aliasing still splits on first write",
    ),
]

PARITY = [
    dict(
        name="map_parity_uncaught_missing_read_none",
        src=HELPER + (
            'func work(tag) -> str: [\n'
            '    letx m: #{"a": 1}\n'
            '    <~ str.from(m["missing"]) + str.from(map.get(m, "nope"))\n'
            ']\n'
            + helper_call() +
            'write(work("t"))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["b:a,b,c:2\n", "nonenone\n"],
        desc="unproven keys decline and VM returns none",
    ),
    dict(
        name="map_parity_large_map_untracked_cap",
        src=HELPER + (
            'func work(tag) -> str: [\n'
            '    letx m: #{}\n'
            '    letx i: 0\n'
            '    cycle while i <| 40: [\n'
            '        m["k" + str.from(i)] = i\n'
            '        i = i + 1\n'
            '    ]\n'
            '    <~ str.from(map.len(m))\n'
            ']\n'
            + helper_call() +
            'write(work("t"))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["b:a,b,c:2\n", "40\n"],
        desc="non-literal key loop runs on VM; byte-identical result",
    ),
]


def check_error_strings_verbatim():
    """Static check: every map error string set by sjit_rt.c must appear
    verbatim in vm.c (no new user-facing SJIT-only error text)."""
    rt = open(os.path.join(ROOT, "src", "sjit", "sjit_rt.c"),
              encoding="utf-8").read()
    vm = open(os.path.join(ROOT, "src", "vm.c"), encoding="utf-8").read()
    msgs = re.findall(r'rt_set_err\(ex,\s*"((?:[^"\\\\]|\\\\.)*)"\)', rt)
    missing = [m for m in msgs if m not in vm]
    return msgs, missing


def main():
    if len(sys.argv) < 3:
        print("usage: sjit_map_cow_corpus.py <bloomx> <vmonly> [name-filter]")
        return 2
    binary, vmonly = sys.argv[1], sys.argv[2]
    flt = sys.argv[3] if len(sys.argv) > 3 else None

    msgs, missing = check_error_strings_verbatim()
    if missing:
        print("FAIL: runtime error strings not verbatim in vm.c: %r" % (missing,))
        return 1
    print("sjit_map_cow_corpus: %d runtime error strings checked verbatim against vm.c" %
          len(msgs))

    all_sc = [dict(s, group="cow") for s in SCENARIOS] + \
             [dict(s, group="parity") for s in PARITY]
    if flt:
        all_sc = [s for s in all_sc if flt in s["name"]]
    # Every named quirk entry must be present (Master's Q4: no exceptions).
    required = [
        "quirk_map_missing_key_read_returns_none",
        "quirk_map_int_key_reads_position_and_error_wording",
        "quirk_map_duplicate_key_keeps_first_position",
        "quirk_map_del_missing_key_noop_no_cow_split",
        "quirk_map_merge_ordering_deferred",
    ]
    names = set()
    for sc in all_sc:
        if sc["name"] in names:
            print("FAIL: duplicate scenario name %s" % sc["name"])
            return 1
        names.add(sc["name"])
    if not flt:
        for r in required:
            if r not in names:
                print("FAIL: missing required named quirk entry %s" % r)
                return 1
    bad = 0
    for sc in all_sc:
        ok, detail, st = run_scenario(binary, vmonly, sc)
        tag = "%s %s" % (sc["group"], sc["name"])
        if ok:
            print("PASS [%s] %s  native=%d compiled=%d errors=%d  (%s)" %
                  (sc["group"], sc["name"], st["native"], st["compiled"],
                   st["errors"], sc["desc"]))
        else:
            bad += 1
            print("FAIL [%s]\n%s\n--- source ---\n%s" % (tag, detail, sc["src"]))
    print("sjit_map_cow_corpus: %d scenarios, %d failures, 100%% match required" %
          (len(all_sc), bad))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
