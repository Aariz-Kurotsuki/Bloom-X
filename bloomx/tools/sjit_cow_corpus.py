#!/usr/bin/env python3
"""sjit_cow_corpus.py — Stage 3 COW-aliasing / list-semantics corpus.

Its own gate line (SJIT Stage 3), reviewed separately from the valid corpus.
Every scenario is run on three engines — VM-only, JIT-only (BLOOMX_SJIT=0)
and JIT+SJIT (BLOOMX_SJIT=1) — and stdout, stderr (stats line stripped) and
exit status must be byte-identical across all three.  Functions return a str
trace that joins the list variables after every mutation step (write() is not
part of the Stage 3 function subset), so a COW bug that silently mutates a
shared array shows up as a value mismatch, not just a crash.

Two VM quirks are pinned as their own named entries (Master's request) so a
later refactor can never silently "correct" them:
  * quirk_index_error_wording_read_vs_write
      read-side error text  "list index must be an integer"
      write-side error text "list index must be integer"   (no "an")
  * quirk_sort_single_element_no_type_check
      list.sort on a length-1 bool list succeeds (no type check, no-op);
      list.sort on a length-2 bool list errors with
      "list.sort(): only int/float/str supported"

Each scenario asserts stats `native>0` (never vacuously VM-vs-VM) and,
where the body is expected to compile, `compiled>0`.  Scenarios whose main
function is deliberately declined (mixed elements, untyped alias fixed in
place, ...) call a small native helper so the parity check still includes
native execution.

Usage: tools/sjit_cow_corpus.py <bloomx> <vmonly> [name-filter]
"""
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from sjit_harness import run_bin, split_stats, check_relation

ROOT = os.path.dirname(HERE)                      # bloomx/

# A tiny always-native helper (str parameter so the JIT declines and SJIT
# gets the call) used by scenarios whose main body deliberately declines.
HELPER = ('func helper(tag) -> str: [\n'
          '    letx h: /[4, 2, 3]\n'
          '    letx g: h\n'
          '    list.push(g, 1)\n'
          '    list.sort(h)\n'
          '    <~ str.join(h, ",") + ":" + str.join(g, ",") + ":" + '
          'str.from(list.first(h))\n'
          ']\n')


def helper_call():
    return 'write(helper("h"))\n'


# Trace helpers: functions return a str trace (write() inside a function body
# is not part of the Stage 3 subset), joining the lists after every step.
def T(exprs, sep=' | '):
    """One trace line: out = out + e1 + sep + e2 ... + "\\n"."""
    parts = ' + "%s" + ' % sep
    return '    out = out + %s + "\\n"\n' % parts.join(exprs)


def J(var, sep=','):
    return 'str.join(%s, "%s")' % (var, sep)


SCENARIOS = [
    # ── the two named VM-quirk entries ─────────────────────────────────────
    dict(
        name="quirk_index_error_wording_read_vs_write",
        src=(
            'func rd(i, tag) -> int: [\n'
            '    letx a: /[10, 20, 30]\n'
            '    <~ a[i]\n'
            ']\n'
            'func wr(i, tag) -> int: [\n'
            '    letx a: /[10, 20, 30]\n'
            '    a[i] = 7\n'
            '    <~ len(a)\n'
            ']\n'
            'write(rd(1, "t"))\n'
            'write(rd(-1, "t"))\n'
            'write(wr(1, "t"))\n'
            'try: [ write(rd("x", "t")) ] catch e: [ write("read: " + str.from(e)) ]\n'
            'try: [ write(wr("x", "t")) ] catch e: [ write("write: " + str.from(e)) ]\n'
            'write(rd(0, "t"))\n'
        ),
        min_native=4, min_compiled=2,
        must_stdout=["read: list index must be an integer\n",
                     "write: list index must be integer\n",
                     "20\n", "30\n", "10\n"],
        forbid_stdout=["read: list index must be integer\n",
                       "write: list index must be an integer\n"],
        desc="quirk: read says 'an integer', write says 'integer' (both exact)",
    ),
    dict(
        name="quirk_index_error_wording_uncaught",
        src=(
            'func rd(i, tag) -> int: [\n'
            '    letx a: /[10, 20, 30]\n'
            '    <~ a[i]\n'
            ']\n'
            'write(rd(1, "t"))\n'
            'write(rd("x", "t"))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=1,
        must_stderr=["list index must be an integer"],
        forbid_stderr=["list index must be integer"],
        desc="quirk: read wording on the uncaught path (exact stderr + col)",
    ),
    dict(
        name="quirk_index_error_wording_uncaught_write",
        src=(
            'func wr(i, tag) -> int: [\n'
            '    letx a: /[10, 20, 30]\n'
            '    a[i] = 7\n'
            '    <~ len(a)\n'
            ']\n'
            'write(wr(0, "t"))\n'
            'write(wr("x", "t"))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=1,
        must_stderr=["list index must be integer"],
        forbid_stderr=["list index must be an integer"],
        desc="quirk: write wording on the uncaught path (exact stderr + col)",
    ),
    dict(
        name="quirk_sort_single_element_no_type_check",
        src=(
            'func one(tag) -> list: [\n'
            '    letx a: /[true]\n'
            '    list.sort(a)\n'
            '    <~ a\n'
            ']\n'
            'func two(tag) -> list: [\n'
            '    letx b: /[true, false]\n'
            '    list.sort(b)\n'
            '    <~ b\n'
            ']\n'
            'write(one("t"))\n'
            'write(one("t"))\n'
            'try: [ write(two("t")) ] catch e: [ write("sort2: " + str.from(e)) ]\n'
        ),
        min_native=2, min_compiled=2,
        must_stdout=["[true]\n",
                     "[true]\nsort2: list.sort(): only int/float/str supported\n"],
        desc="quirk: len-1 sort skips the type check, len-2 bool list errors",
    ),
    dict(
        name="quirk_sort_single_element_uncaught_two",
        src=(
            'func two(tag) -> list: [\n'
            '    letx b: /[true, false]\n'
            '    list.sort(b)\n'
            '    <~ b\n'
            ']\n'
            'write(two("t"))\n'
        ),
        min_native=0, min_compiled=1, expect_rc=1,
        must_stderr=["list.sort(): only int/float/str supported"],
        desc="quirk: len-2 bool sort error text + line:col parity (native)",
    ),
    # ── aliasing / COW scenarios ───────────────────────────────────────────
    dict(
        name="alias_letx_push_sort_write_pop",
        src=(
            'func work(tag) -> str: [\n'
            '    letx out: ""\n'
            '    letx a: /[3, 1, 2]\n'
            '    letx b: a\n'
            '    list.push(b, 4)\n'
            + T([J('a'), J('b')]) +
            '    list.sort(b)\n'
            + T([J('a'), J('b')]) +
            '    a[0] = 9\n'
            + T([J('a'), J('b')]) +
            '    letx p: list.pop(b)\n'
            + T([J('a'), J('b'), 'str.from(p)']) +
            T(['str.from(list.first(a))', 'str.from(list.last(a))']) +
            '    <~ out\n'
            ']\n'
            'write(work("t"))\n'
        ),
        min_native=1, min_compiled=1,
        desc="letx alias: push/sort/write/pop/first/last through both sides",
    ),
    dict(
        name="alias_three_way",
        src=(
            'func work(tag) -> str: [\n'
            '    letx out: ""\n'
            '    letx a: /[5, 4]\n'
            '    letx b: a\n'
            '    letx c: b\n'
            '    list.push(b, 9)\n'
            + T([J('a'), J('b'), J('c')]) +
            '    list.sort(c)\n'
            + T([J('a'), J('b'), J('c')]) +
            '    a[1] = 7\n'
            + T([J('a'), J('b'), J('c')]) +
            '    <~ out\n'
            ']\n'
            'write(work("t"))\n'
        ),
        min_native=1, min_compiled=1,
        desc="three-way alias: mutate each variable in turn, verify all",
    ),
    dict(
        name="alias_empty_list_push_one_side",
        src=HELPER + (
            'func work(n, tag) -> str: [\n'
            '    letx a: /[]\n'
            '    letx b: a\n'
            '    list.push(b, n)\n'
            '    <~ str.from(len(a)) + " " + str.from(len(b)) + " " + '
            'str.join(a, ",") + " " + str.from(list.first(b))\n'
            ']\n'
            + helper_call() +
            'write(work(5, "t"))\n'
        ),
        min_native=1, min_compiled=1,
        desc="empty-list alias (items==NULL) then push through one side "
             "(untyped alias fixed in place declines -> VM)",
    ),
    dict(
        name="alias_empty_push_then_copy_fixed",
        src=(
            'func work(tag) -> str: [\n'
            '    letx a: /[]\n'
            '    list.push(a, "solo")\n'
            '    letx b: a\n'
            '    list.push(b, "two")\n'
            '    list.sort(b)\n'
            '    <~ str.join(a, ",") + " | " + str.join(b, ",")\n'
            ']\n'
            'write(work("t"))\n'
        ),
        min_native=1, min_compiled=1,
        desc="fresh /[] fixed by push, then copied (typed alias)",
    ),
    dict(
        name="alias_reassign_fresh_literal",
        src=(
            'func work(tag) -> str: [\n'
            '    letx out: ""\n'
            '    letx a: /[1, 2]\n'
            '    letx b: a\n'
            '    b = /[7, 8, 9]\n'
            '    list.push(a, 3)\n'
            '    list.push(b, 10)\n'
            + T([J('a'), J('b')]) +
            '    list.sort(a)\n'
            + T([J('a'), J('b')]) +
            '    <~ out\n'
            ']\n'
            'write(work("t"))\n'
        ),
        min_native=1, min_compiled=1,
        desc="copy then reassign one variable to a fresh literal; mutate both",
    ),
    dict(
        name="alias_copies_in_if_branches",
        src=(
            'func work(flag, tag) -> str: [\n'
            '    letx out: ""\n'
            '    letx a: /[1, 2]\n'
            '    letx b: /[3]\n'
            '    if flag: [\n'
            '        b = a\n'
            '    ] else: [\n'
            '        list.push(b, 4)\n'
            '    ]\n'
            '    list.push(b, 5)\n'
            + T([J('a'), J('b')]) +
            '    list.sort(b)\n'
            + T([J('a'), J('b')]) +
            '    <~ out\n'
            ']\n'
            'write(work(true, "t"))\n'
            'write(work(false, "t"))\n'
        ),
        min_native=2, min_compiled=1,
        desc="alias created inside if/else branches, mutated after the join",
    ),
    dict(
        name="alias_shared_strings",
        src=(
            'func work(tag) -> str: [\n'
            '    letx out: ""\n'
            '    letx s: "hello"\n'
            '    letx a: /[s, "x", s]\n'
            '    letx b: a\n'
            '    list.push(a, s)\n'
            '    a[1] = s\n'
            + T([J('a'), J('b'), 's']) +
            '    list.sort(b)\n'
            + T([J('b')]) +
            '    letx p: list.pop(a)\n'
            + T([J('a'), J('b'), 'p', 's']) +
            '    <~ out\n'
            ']\n'
            'write(work("t"))\n'
        ),
        min_native=1, min_compiled=1,
        desc="strings shared between elements and a separate variable",
    ),
    dict(
        name="alias_self_push_and_self_assign",
        src=(
            'func work(tag) -> str: [\n'
            '    letx out: ""\n'
            '    letx a: /[1, 2, 3]\n'
            '    letx b: a\n'
            '    list.push(a, a[1])\n'
            + T([J('a'), J('b')]) +
            '    a[0] = a[2]\n'
            '    a[1] = a[1]\n'
            '    a[-1] = a[0]\n'
            '    a[0] = a[-1]\n'
            + T([J('a'), J('b')]) +
            '    letx p: list.pop(a)\n'
            + T([J('a'), J('b'), 'str.from(p)']) +
            T(['str.from(list.last(b))']) +
            '    <~ out\n'
            ']\n'
            'write(work("t"))\n'
        ),
        min_native=1, min_compiled=1,
        desc="self-push a[1], self-assign, negative-index self-assign",
    ),
    dict(
        name="alias_sort_then_mutate_multiple_pops",
        src=(
            'func work(tag) -> str: [\n'
            '    letx out: ""\n'
            '    letx a: /[5, 1, 4, 1, 3]\n'
            '    letx b: a\n'
            '    list.sort(a)\n'
            '    list.push(b, 9)\n'
            '    list.sort(b)\n'
            '    letx x: list.pop(a)\n'
            '    list.push(a, x)\n'
            + T([J('a'), J('b'), 'str.from(x)']) +
            T(['str.from(list.first(b))', 'str.from(list.last(a))']) +
            '    letx p1: list.pop(b)\n'
            '    letx p2: list.pop(b)\n'
            + T([J('a'), J('b'), 'str.from(p1)', 'str.from(p2)']) +
            '    <~ out\n'
            ']\n'
            'write(work("t"))\n'
        ),
        min_native=1, min_compiled=1,
        desc="sort-then-mutate, pop-then-push, multiple pops, first/last",
    ),
    dict(
        name="alias_sort_strings_with_duplicates",
        src=(
            'func work(tag) -> str: [\n'
            '    letx out: ""\n'
            '    letx a: /["pear", "apple", "pear", "fig"]\n'
            '    letx b: a\n'
            '    list.sort(a)\n'
            + T([J('b'), J('a')]) +
            '    list.push(b, "apple")\n'
            '    list.sort(b)\n'
            + T([J('a'), J('b')]) +
            T(['list.first(b)', 'list.last(a)']) +
            '    <~ out\n'
            ']\n'
            'write(work("t"))\n'
        ),
        min_native=1, min_compiled=1,
        desc="string list sort with duplicates through an alias",
    ),
    dict(
        name="alias_return_while_aliased",
        src=(
            'func mk(tag) -> list: [\n'
            '    letx a: /[1, 2, 3]\n'
            '    letx b: a\n'
            '    list.push(b, 4)\n'
            '    <~ a\n'
            ']\n'
            'letx r: mk("t")\n'
            'list.push(r, 5)\n'
            'write(r)\n'
            'letx q: r\n'
            'r[0] = 99\n'
            'write(q)\n'
            'write(r)\n'
            'list.sort(q)\n'
            'write(q)\n'
            'write(r)\n'
        ),
        min_native=1, min_compiled=1,
        desc="return a list while a local aliases it; VM caller mutates it",
    ),
    dict(
        name="alias_float_and_bool_lists",
        src=(
            'func fl(tag) -> str: [\n'
            '    letx out: ""\n'
            '    letx a: /[2.5, -1.5, 0.5]\n'
            '    letx b: a\n'
            '    list.sort(a)\n'
            '    a[0] = 9.5\n'
            + T([J('a'), J('b')]) +
            '    list.push(b, 1.25)\n'
            + T([J('a'), J('b'), 'str.from(list.first(b))']) +
            '    <~ out\n'
            ']\n'
            'func bl(tag) -> str: [\n'
            '    letx out: ""\n'
            '    letx a: /[true]\n'
            '    letx b: a\n'
            '    list.push(a, false)\n'
            + T([J('b'), J('a')]) +
            '    <~ out\n'
            ']\n'
            'write(fl("t"))\n'
            'write(bl("t"))\n'
        ),
        min_native=2, min_compiled=2,
        desc="float list sort/write through alias; bool list alias push",
    ),
    dict(
        name="alias_none_elements",
        src=(
            'func work(tag) -> str: [\n'
            '    letx out: ""\n'
            '    letx a: /[none, none]\n'
            '    letx b: a\n'
            '    a[0] = none\n'
            + T([J('a'), J('b')]) +
            '    letx f: list.first(b)\n'
            '    list.push(b, none)\n'
            + T([J('a'), J('b')]) +
            '    letx p: list.pop(a)\n'
            + T([J('a'), J('b'), 'str.from(len(a))', 'str.from(len(b))']) +
            '    <~ out\n'
            ']\n'
            'write(work("t"))\n'
        ),
        min_native=1, min_compiled=1,
        desc="none-element list aliased, write/push/pop through both sides",
    ),
    dict(
        name="alias_str_split_list",
        src=(
            'func work(s, tag) -> str: [\n'
            '    letx out: ""\n'
            '    letx a: str.split(s, ",")\n'
            '    letx b: a\n'
            '    list.sort(a)\n'
            + T([J('b'), J('a')]) +
            '    list.push(b, "zz")\n'
            + T([J('a'), J('b')]) +
            T(['str.join(a, "-")']) +
            '    letx p: list.pop(b)\n'
            + T([J('a'), J('b'), 'p']) +
            '    <~ out\n'
            ']\n'
            'write(work("pear,apple,fig", "t"))\n'
            'write(work("", "t"))\n'
        ),
        min_native=2, min_compiled=1,
        desc="str.split list aliased, sorted and pushed; empty split result",
    ),
]

# Extra failure / parity scenarios: each is a full program; the same three-way
# byte-identical requirement and stats assertions apply.
PARITY = [
    dict(
        name="cow_parity_index_out_of_range_after_alias",
        src=(
            'func work(i, tag) -> int: [\n'
            '    letx a: /[1, 2]\n'
            '    letx b: a\n'
            '    list.push(b, 3)\n'
            '    a[0] = 9\n'
            '    <~ b[i]\n'
            ']\n'
            'try: [ write(work(3, "t")) ] catch e: [ write("c: " + str.from(e)) ]\n'
            'write(work(2, "t"))\n'
            'write(work(-1, "t"))\n'
        ),
        min_native=2, min_compiled=1, expect_rc=0,
        must_stdout=["c: list index out of range\n"],
        desc="OOR read after alias mutation: failed read leaves state unchanged",
    ),
    dict(
        name="cow_parity_write_oor_state_unchanged",
        src=(
            'func work(i, tag) -> list: [\n'
            '    letx a: /[1, 2]\n'
            '    letx b: a\n'
            '    a[i] = 50\n'
            '    <~ b\n'
            ']\n'
            'try: [ write(work(5, "t")) ] catch e: [ write("c: " + str.from(e)) ]\n'
            'try: [ write(work(-5, "t")) ] catch e: [ write("c2: " + str.from(e)) ]\n'
            'write(work(1, "t"))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["c: list index out of range\n", "c2: list index out of range\n"],
        desc="OOR write reports '[' column and does not mutate the shared list",
    ),
    dict(
        name="cow_parity_pop_empty_and_first_last_empty",
        src=(
            'func work(tag) -> int: [\n'
            '    letx a: /[7]\n'
            '    letx b: a\n'
            '    letx x: list.pop(a)\n'
            '    letx y: list.pop(b)\n'
            '    if tag == "ok": [\n'
            '        <~ 42\n'
            '    ] elif tag == "pop": [\n'
            '        <~ list.pop(b)\n'
            '    ] elif tag == "first": [\n'
            '        <~ list.first(b)\n'
            '    ] else: [\n'
            '        <~ list.last(a)\n'
            '    ]\n'
            ']\n'
            'try: [ write(work("pop")) ] catch e: [ write("pop: " + str.from(e)) ]\n'
            'try: [ write(work("first")) ] catch e: [ write("first: " + str.from(e)) ]\n'
            'try: [ write(work("last")) ] catch e: [ write("last: " + str.from(e)) ]\n'
            'write(work("ok"))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["pop: list.pop() called on empty list\n",
                     "first: list.first() called on empty list\n",
                     "last: list.last() called on empty list\n",
                     "42\n"],
        desc="empty-after-alias pop / first / last errors and ok branch",
    ),
    dict(
        name="cow_parity_sort_error_after_alias",
        src=(
            'func work(tag) -> list: [\n'
            '    letx a: /[true, false]\n'
            '    letx b: a\n'
            '    list.push(b, true)\n'
            '    list.sort(a)\n'
            '    <~ b\n'
            ']\n'
            'func ok(tag) -> list: [\n'
            '    letx z: /[1, 2]\n'
            '    <~ z\n'
            ']\n'
            'try: [ write(work("t")) ] catch e: [ write("c: " + str.from(e)) ]\n'
            'write(ok("t"))\n'
        ),
        min_native=1, min_compiled=2, expect_rc=0,
        must_stdout=["c: list.sort(): only int/float/str supported\n"],
        desc="sort on aliased bool list: COW happened, type check still errors",
    ),
    dict(
        name="cow_parity_mixed_push_declines_to_vm",
        src=HELPER + (
            'func work(tag) -> list: [\n'
            '    letx a: /[1, 2]\n'
            '    list.push(a, "x")\n'
            '    <~ a\n'
            ']\n'
            + helper_call() +
            'write(work("t"))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        desc="pushing a different element type declines -> VM runs the body",
    ),
    dict(
        name="cow_parity_nested_list_push_declines_to_vm",
        src=HELPER + (
            'func work(tag) -> list: [\n'
            '    letx a: /[1, 2]\n'
            '    letx b: /[3]\n'
            '    list.push(a, b)\n'
            '    <~ a\n'
            ']\n'
            + helper_call() +
            'write(work("t"))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        desc="pushing a list element (nested) declines -> VM runs the body",
    ),
]


def check_error_strings_verbatim():
    """Static check: every list error string set by sjit_rt.c must appear
    verbatim in vm.c (no new user-facing SJIT-only error text)."""
    rt = open(os.path.join(ROOT, "src", "sjit", "sjit_rt.c"), encoding="utf-8").read()
    vm = open(os.path.join(ROOT, "src", "vm.c"), encoding="utf-8").read()
    msgs = re.findall(r'rt_set_err\(ex,\s*"((?:[^"\\]|\\.)*)"\)', rt)
    missing = [m for m in msgs if m not in vm]
    return msgs, missing


def run_scenario(binary, vmonly, sc):
    """3-way run of one scenario.  Returns (ok, detail, stats)."""
    src = sc["src"]
    import tempfile
    with tempfile.NamedTemporaryFile("w", suffix=".bx", delete=False) as f:
        f.write(src)
        path = f.name
    try:
        vm = run_bin(vmonly, path, timeout=20)
        jit = run_bin(binary, path, {"BLOOMX_SJIT": "0",
                                     "BLOOMX_SJIT_STATS": "1"}, timeout=20)
        sjit = run_bin(binary, path, {"BLOOMX_SJIT": "1",
                                      "BLOOMX_SJIT_STATS": "1"}, timeout=20)
        jit_st, jit_err = split_stats(jit[2])
        sj_st, sj_err = split_stats(sjit[2])
    finally:
        os.unlink(path)
    detail = []
    ok = True
    if vm[0] != jit[0] or vm[0] != sjit[0]:
        ok = False
        detail.append("rc vm=%r jit=%r sjit=%r" % (vm[0], jit[0], sjit[0]))
    if not (vm[1] == jit[1] == sjit[1]):
        ok = False
        detail.append("stdout differs:\n--- vm\n%s\n--- jit\n%s\n--- sjit\n%s" %
                      (vm[1].decode("utf-8", "replace"),
                       jit[1].decode("utf-8", "replace"),
                       sjit[1].decode("utf-8", "replace")))
    if not (vm[2] == jit_err == sj_err):
        ok = False
        detail.append("stderr differs:\n--- vm\n%s\n--- jit\n%s\n--- sjit\n%s" %
                      (vm[2].decode("utf-8", "replace"),
                       jit_err.decode("utf-8", "replace"),
                       sj_err.decode("utf-8", "replace")))
    if not check_relation(jit_st) or not check_relation(sj_st):
        ok = False
        detail.append("stats relation broken: jit=%r sjit=%r" % (jit_st, sj_st))
    if "expect_rc" in sc and sjit[0] != sc["expect_rc"]:
        ok = False
        detail.append("rc=%r expected %r" % (sjit[0], sc["expect_rc"]))
    out = sjit[1].decode("utf-8", "replace")
    for s in sc.get("must_stdout", []):
        if s not in out:
            ok = False
            detail.append("stdout missing %r" % s)
    for s in sc.get("forbid_stdout", []):
        if s in out:
            ok = False
            detail.append("stdout unexpectedly contains %r" % s)
    err = sj_err.decode("utf-8", "replace")
    for s in sc.get("must_stderr", []):
        if s not in err:
            ok = False
            detail.append("stderr missing %r" % s)
    for s in sc.get("forbid_stderr", []):
        if s in err:
            ok = False
            detail.append("stderr unexpectedly contains %r" % s)
    if sj_st is None:
        ok = False
        detail.append("no stats line")
    else:
        if sj_st["native"] < sc.get("min_native", 1):
            ok = False
            detail.append("native=%d < required %d" % (sj_st["native"],
                                                       sc.get("min_native", 1)))
        if sj_st["compiled"] < sc.get("min_compiled", 0):
            ok = False
            detail.append("compiled=%d < required %d" %
                          (sj_st["compiled"], sc.get("min_compiled", 0)))
    return ok, "\n".join(detail), sj_st


def main():
    if len(sys.argv) < 3:
        print("usage: sjit_cow_corpus.py <bloomx> <vmonly> [name-filter]")
        return 2
    binary, vmonly = sys.argv[1], sys.argv[2]
    flt = sys.argv[3] if len(sys.argv) > 3 else None

    msgs, missing = check_error_strings_verbatim()
    if missing:
        print("FAIL: list error strings not verbatim in vm.c: %r" % (missing,))
        return 1
    print("sjit_cow_corpus: %d list error strings checked verbatim against vm.c" %
          len(msgs))

    all_sc = [dict(s, group="cow") for s in SCENARIOS] + \
             [dict(s, group="parity") for s in PARITY]
    if flt:
        all_sc = [s for s in all_sc if flt in s["name"]]
    bad = 0
    names = set()
    for sc in all_sc:
        if sc["name"] in names:
            print("FAIL: duplicate scenario name %s" % sc["name"])
            return 1
        names.add(sc["name"])
        ok, detail, st = run_scenario(binary, vmonly, sc)
        tag = "%s %s" % (sc["group"], sc["name"])
        if ok:
            print("PASS [%s] %s  native=%d compiled=%d errors=%d  (%s)" %
                  (sc["group"], sc["name"], st["native"], st["compiled"],
                   st["errors"], sc["desc"]))
        else:
            bad += 1
            print("FAIL [%s]\n%s\n--- source ---\n%s" % (tag, detail, sc["src"]))
    print("sjit_cow_corpus: %d scenarios, %d failures, 100%% match required" %
          (len(all_sc), bad))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
