#!/usr/bin/env python3
"""sjit_call_corpus.py — Stage 5a direct-call / inline-call corpus.

Every scenario is run on three engines (VM-only, JIT-only with BLOOMX_SJIT=0,
JIT+SJIT with BLOOMX_SJIT=1); stdout, stderr (stats line stripped) and exit
status must be byte-identical across all three.  Scenarios assert stats
(never vacuously VM-vs-VM) and pin values with must_stdout / must_stderr.

What Stage 5a is allowed to do (see docs/archive/sjit/SJIT_STAGE5_PROPOSAL.md):
  * a direct call `f(args)` in a SJIT-shaped function body to a plain name
    (no '.', not a VM special form / builtin, not a caller local/parameter)
    that resolves in the caller's lookup env to a function with a chunk,
    exact arity, no defaults and a pure leaf body (only its own parameters
    and body `letx` locals; one `<~ expr`, the last body statement; no user
    calls inside the body) is compiled inline;
  * every inlined callee binding is recorded in the compiled spec and
    re-validated against the live lookup env on every native entry; any
    mismatch deopts the whole caller to the VM;
  * everything else declines the whole caller to the VM (never errors).

Usage: tools/sjit_call_corpus.py <bloomx> <vmonly> [name-filter]
"""
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from sjit_cow_corpus import run_scenario


SCENARIOS = [
    # ── straightforward inlining ──────────────────────────────────────────
    dict(
        name="call_string_leaf_inlined",
        src=(
            'func shout(s) -> str: [\n'
            '    letx t: str.upper(s)\n'
            '    <~ t + "!"\n'
            ']\n'
            'func wrap(s) -> str: [\n'
            '    <~ shout(s) + "?"\n'
            ']\n'
            'write(wrap("hi"))\n'
            'write(wrap("yo"))\n'
        ),
        min_native=2, min_compiled=1, expect_rc=0,
        must_stdout=["HI!?\n", "YO!?\n"],
        desc="direct str leaf callee inlined; caller runs native",
    ),
    dict(
        name="call_int_leaf_inlined_str_caller",
        src=(
            'func slen(x) -> int: [\n'
            '    <~ len(x)\n'
            ']\n'
            'func twice(s, tag) -> str: [\n'
            '    letx a: slen(s)\n'
            '    <~ str.from(a) + ":" + str.from(slen(tag))\n'
            ']\n'
            'write(twice("abc", "t"))\n'
            'write(twice("x", "tag"))\n'
        ),
        min_native=2, min_compiled=1, expect_rc=0,
        must_stdout=["3:1\n", "1:3\n"],
        desc="int-returning len() callee inlined twice into a str-parameter caller",
    ),
    dict(
        name="call_nested_argument_calls",
        src=(
            'func up(s) -> str: [\n'
            '    <~ str.upper(s)\n'
            ']\n'
            'func bracket(s) -> str: [\n'
            '    <~ "[" + s + "]"\n'
            ']\n'
            'func chain(s, tag) -> str: [\n'
            '    <~ bracket(up(s))\n'
            ']\n'
            'write(chain("ab", "t"))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["[AB]\n"],
        desc="call in argument position of another inlined call",
    ),
    dict(
        name="call_two_callees_and_repeat",
        src=(
            'func alpha(s) -> str: [\n'
            '    <~ "a:" + str.lower(s)\n'
            ']\n'
            'func beta(s) -> str: [\n'
            '    <~ "b:" + str.upper(s)\n'
            ']\n'
            'func work(s) -> str: [\n'
            '    <~ beta(s) + "|" + alpha(s) + "|" + beta(s)\n'
            ']\n'
            'write(work("Ab"))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["b:AB|a:ab|b:AB\n"],
        desc="two distinct callees plus a repeated call in one caller",
    ),
    dict(
        name="call_callee_with_if_and_letx",
        src=(
            'func pick(s, flag) -> str: [\n'
            '    letx out: s\n'
            '    if flag: [ out = str.upper(s) ]\n'
            '    <~ out\n'
            ']\n'
            'func work(s) -> str: [\n'
            '    <~ pick(s, true) + pick(s, false)\n'
            ']\n'
            'write(work("ab"))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["ABab\n"],
        desc="callee body with an if (no return) and letx local",
    ),
    dict(
        name="call_callee_locals_shadow_caller_locals",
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
            'write(g("a"))\n'
            'write(g("b"))\n'
        ),
        min_native=2, min_compiled=1, expect_rc=0,
        must_stdout=["a?a!\n", "b?b!\n"],
        desc="callee locals share names with caller locals (fresh scope)",
    ),
    dict(
        name="call_three_params_mixed",
        src=(
            'func mix(a, b, c) -> str: [\n'
            '    <~ a + ":" + str.from(b) + ":" + c\n'
            ']\n'
            'func work(tag, n) -> str: [\n'
            '    <~ mix("x", n, tag)\n'
            ']\n'
            'write(work("T", 7))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["x:7:T\n"],
        desc="three-parameter callee with str/int/str arguments",
    ),
    dict(
        name="call_bool_float_arguments",
        src=(
            'func flip(b) -> bool: [\n'
            '    <~ not b\n'
            ']\n'
            'func fmt(f) -> str: [\n'
            '    <~ "<" + str.from(f) + ">"\n'
            ']\n'
            'func work(b, f, tag) -> str: [\n'
            '    <~ str.from(flip(b)) + fmt(f)\n'
            ']\n'
            'write(work(true, 1.5, "t"))\n'
            'write(work(false, -0.25, "t"))\n'
        ),
        min_native=2, min_compiled=1, expect_rc=0,
        must_stdout=["false<1.5>\n", "true<-0.25>\n"],
        desc="bool and float values cross the inlined call boundary",
    ),
    dict(
        name="call_callee_returns_none",
        src=(
            'func noop(x) -> none: [\n'
            '    <~ none\n'
            ']\n'
            'func work(s) -> str: [\n'
            '    letx z: noop(s)\n'
            '    <~ s + "!"\n'
            ']\n'
            'write(work("ok"))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["ok!\n"],
        desc="callee returning none (result bound and ignored)",
    ),

    # ── list / map value semantics across the inlined boundary ────────────
    dict(
        name="call_list_arg_push_cows_caller_list",
        src=(
            'func pushone(xs) -> list: [\n'
            '    list.push(xs, 9)\n'
            '    <~ xs\n'
            ']\n'
            'func work(tag) -> str: [\n'
            '    letx base: /[1, 2]\n'
            '    letx got: pushone(base)\n'
            '    <~ str.from(len(base)) + ":" + str.from(len(got)) + ":" + str.from(got[2])\n'
            ']\n'
            'write(work("t"))\n'
            'write(work("u"))\n'
        ),
        min_native=2, min_compiled=1, expect_rc=0,
        must_stdout=["2:3:9\n", "2:3:9\n"],
        desc="callee list.push splits from the caller's list (COW)",
    ),
    dict(
        name="call_list_returned_alias_caller_mutates",
        src=(
            'func add_sentinel(xs) -> list: [\n'
            '    list.push(xs, 99)\n'
            '    <~ xs\n'
            ']\n'
            'func work(tag) -> str: [\n'
            '    letx base: /[1, 2]\n'
            '    letx r: add_sentinel(base)\n'
            '    r[0] = 5\n'
            '    <~ str.join(base, ",") + "|" + str.join(r, ",")\n'
            ']\n'
            'write(work("t"))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["1,2|5,2,99\n"],
        desc="caller mutation of returned list still splits from caller's original",
    ),
    dict(
        name="call_list_fresh_literal_arg",
        src=(
            'func pushone(xs) -> list: [\n'
            '    list.push(xs, 9)\n'
            '    list.sort(xs)\n'
            '    <~ xs\n'
            ']\n'
            'func work(tag) -> str: [\n'
            '    letx r: pushone(/[7, 3])\n'
            '    <~ str.join(r, ",")\n'
            ']\n'
            'write(work("t"))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["3,7,9\n"],
        desc="fresh list literal passed by value into callee, mutated, returned",
    ),
    dict(
        name="call_map_arg_write_cows_caller_map",
        src=(
            'func bump(m) -> map: [\n'
            '    m["c"] = 3\n'
            '    <~ m\n'
            ']\n'
            'func work(tag) -> str: [\n'
            '    letx base: #{"a": 1, "b": 2}\n'
            '    letx g: bump(base)\n'
            '    <~ str.join(map.keys(base), ",") + "|" + str.join(map.keys(g), ",") + "=" + str.from(g["c"])\n'
            ']\n'
            'write(work("t"))\n'
            'write(work("u"))\n'
        ),
        min_native=2, min_compiled=1, expect_rc=0,
        must_stdout=["a,b|a,b,c=3\n", "a,b|a,b,c=3\n"],
        desc="callee map write splits from the caller's map (COW)",
    ),
    dict(
        name="call_map_template_in_callee_isolated",
        src=(
            'func keys_of(tag) -> str: [\n'
            '    letx m: #{"a": 1, "b": 2}\n'
            '    m["c"] = 3\n'
            '    map.del(m, "a")\n'
            '    <~ str.join(map.keys(m), ",")\n'
            ']\n'
            'func work(tag, i) -> str: [\n'
            '    <~ str.from(i) + ":" + keys_of(tag)\n'
            ']\n'
            'write(work("t", 1))\n'
            'write(work("t", 2))\n'
        ),
        min_native=2, min_compiled=1, expect_rc=0,
        must_stdout=["1:b,c\n", "2:b,c\n"],
        desc="template map literal inside an inlined callee resets per call",
    ),

    # ── errors inside inlined callees (message + callee line:col) ─────────
    dict(
        name="call_error_inside_callee_caught",
        src=(
            'func pop_twice(xs) -> int: [\n'
            '    letx a: list.pop(xs)\n'
            '    letx b: list.pop(xs)\n'
            '    <~ len(xs)\n'
            ']\n'
            'func caller(s) -> str: [\n'
            '    letx r: pop_twice(str.split(s, ","))\n'
            '    <~ str.from(r)\n'
            ']\n'
            'try: [ write(caller("a")) ] catch e: [ write("caught:" + e) ]\n'
            'write(caller("a,b,c"))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["caught:list.pop() called on empty list\n", "1\n"],
        desc="error raised inside inlined callee caught with exact VM text",
    ),
    dict(
        name="call_error_inside_callee_uncaught",
        src=(
            'func pop_twice(xs) -> int: [\n'
            '    letx a: list.pop(xs)\n'
            '    letx b: list.pop(xs)\n'
            '    <~ len(xs)\n'
            ']\n'
            'func caller(s) -> int: [\n'
            '    <~ pop_twice(str.split(s, ","))\n'
            ']\n'
            'write(str.from(caller("a,b")))\n'
            'write(str.from(caller("a")))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=1,
        must_stdout=["0\n"],
        must_stderr=["list.pop() called on empty list"],
        desc="uncaught callee error: 3-way byte-identical stderr incl. callee line:col",
    ),
    dict(
        name="call_repeat_error_wording",
        src=(
            'func rep(s, n) -> str: [\n'
            '    <~ str.repeat(s, n)\n'
            ']\n'
            'func work(s, tag) -> str: [\n'
            '    <~ rep(s, -1)\n'
            ']\n'
            'try: [ write(work("ab", "t")) ] catch e: [ write("caught:" + e) ]\n'
            'write(str.repeat("xy", 2))\n'
        ),
        min_native=0, min_compiled=0, expect_rc=0,
        must_stdout=["caught:str.repeat() count must be non-negative\n", "xyxy\n"],
        desc="second callee-side error wording (negative repeat count) via VM",
    ),

    # ── entry requirements: rebinding deopts to the VM ─────────────────────
    dict(
        name="call_rebind_callee_deopts",
        src=(
            'func up(s) -> str: [ <~ str.upper(s) ]\n'
            'func use_up(s) -> str: [ <~ up(s) + "!" ]\n'
            'func down(s) -> str: [ <~ str.lower(s) ]\n'
            'write(use_up("ab"))\n'
            'up = down\n'
            'write(use_up("AB"))\n'
        ),
        min_native=2, min_compiled=2, min_deopt=1, expect_rc=0,
        must_stdout=["AB!\n", "ab!\n"],
        desc="rebinding the inlined callee deopts the caller; VM uses the new binding",
    ),
    dict(
        name="call_rebind_to_nonfunc_errors",
        src=(
            'func up(s) -> str: [ <~ str.upper(s) ]\n'
            'func use_up(s) -> str: [ <~ up(s) + "!" ]\n'
            'write(use_up("ab"))\n'
            'up = 5\n'
            'write(use_up("AB"))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=1,
        must_stdout=["AB!\n"],
        must_stderr=["call target is not a function"],
        desc="rebinding callee to a non-function deopts; VM error text/line:col exact",
    ),
    dict(
        name="call_rebind_wrong_arity_errors",
        src=(
            'func up(s) -> str: [ <~ str.upper(s) ]\n'
            'func two(a, b) -> str: [ <~ a + b ]\n'
            'func use_up(s) -> str: [ <~ up(s) + "!" ]\n'
            'write(use_up("ab"))\n'
            'up = two\n'
            'write(use_up("AB"))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=1,
        must_stdout=["AB!\n"],
        must_stderr=["wrong number of arguments"],
        desc="rebinding callee to a different arity deopts; VM error exact",
    ),
    dict(
        name="call_rebind_back_still_deopts_cleanly",
        src=(
            'func up(s) -> str: [ <~ str.upper(s) ]\n'
            'func down(s) -> str: [ <~ str.lower(s) ]\n'
            'func ask(s) -> str: [ <~ str.upper(s) + "?" ]\n'
            'func use_up(s) -> str: [ <~ up(s) + "!" ]\n'
            'write(use_up("ab"))\n'
            'up = down\n'
            'write(use_up("AB"))\n'
            'up = ask\n'
            'write(use_up("cd"))\n'
            'up = up\n'
            'write(use_up("ef"))\n'
        ),
        min_native=1, min_compiled=1, min_deopt=3, expect_rc=0,
        must_stdout=["AB!\n", "ab!\n", "CD?!\n", "EF?!\n"],
        desc="repeated rebinding keeps deopting; VM always follows the live binding",
    ),

    # ── declined shapes (whole caller falls back to the VM) ───────────────
    dict(
        name="call_self_recursion_declines",
        src=(
            'func rec(s) -> str: [\n'
            '    <~ rec(s)\n'
            ']\n'
            'try: [ write(rec("x")) ] catch e: [ write("caught:" + e) ]\n'
        ),
        min_native=0, min_compiled=0, expect_rc=0,
        must_stdout=["caught:call stack overflow\n"],
        desc="self-recursive call declines to VM (same stack-overflow error)",
    ),
    dict(
        name="call_mutual_recursion_declines",
        src=(
            'letx back: none\n'
            'func fwd(s) -> str: [\n'
            '    <~ back(s)\n'
            ']\n'
            'back = func(s) -> str: [\n'
            '    <~ fwd(s)\n'
            ']\n'
            'try: [ write(fwd("x")) ] catch e: [ write("caught:" + e) ]\n'
        ),
        min_native=0, min_compiled=0, expect_rc=0,
        must_stdout=["caught:call stack overflow\n"],
        desc="mutual recursion through a function value declines to VM (same stack-overflow error)",
    ),
    dict(
        name="call_function_param_inlined",
        src=(
            'func shout(s) -> str: [\n'
            '    <~ str.upper(s) + "!"\n'
            ']\n'
            'func apply(helper, s) -> str: [\n'
            '    <~ helper(s) + "?"\n'
            ']\n'
            'write(apply(shout, "hi"))\n'
            'write(apply(shout, "yo"))\n'
        ),
        min_native=2, min_compiled=1, expect_rc=0,
        must_stdout=["HI!?\n", "YO!?\n"],
        desc="Stage 5b: function-valued parameter callee inlined (same helper cached)",
    ),
    dict(
        name="call_local_alias_inlined",
        src=(
            'func shout(s) -> str: [\n'
            '    <~ str.upper(s) + "!"\n'
            ']\n'
            'func work(s) -> str: [\n'
            '    letx f: shout\n'
            '    <~ f(s) + "?"\n'
            ']\n'
            'write(work("hi"))\n'
            'write(work("yo"))\n'
        ),
        min_native=2, min_compiled=1, expect_rc=0,
        must_stdout=["HI!?\n", "YO!?\n"],
        desc="Stage 5b: letx function alias inlined; entry requirement validated",
    ),
    dict(
        name="call_callee_with_write_declines",
        src=(
            'func noisy(s) -> str: [\n'
            '    write("in:" + s)\n'
            '    <~ str.upper(s)\n'
            ']\n'
            'func work(s) -> str: [\n'
            '    <~ noisy(s)\n'
            ']\n'
            'write(work("hi"))\n'
        ),
        min_native=0, min_compiled=0, expect_rc=0,
        must_stdout=["in:hi\nHI\n"],
        desc="callee using write() (VM special form) declines to VM",
    ),
    dict(
        name="call_callee_captured_mutation_declines",
        src=(
            'letx counter: 0\n'
            'func bump() -> int: [\n'
            '    counter = counter + 1\n'
            '    <~ counter\n'
            ']\n'
            'func work(s) -> str: [\n'
            '    letx a: bump()\n'
            '    <~ str.from(a) + ":" + str.from(counter)\n'
            ']\n'
            'write(work("t"))\n'
            'write(work("t"))\n'
        ),
        min_native=0, min_compiled=0, expect_rc=0,
        must_stdout=["1:1\n", "2:2\n"],
        desc="callee mutating a captured outer variable declines; VM state shared",
    ),
    dict(
        name="call_callee_default_params_decline",
        src=(
            'func addd(x, y = 2) -> str: [\n'
            '    <~ str.from(x) + ":" + str.from(y)\n'
            ']\n'
            'func work(s) -> str: [\n'
            '    <~ addd(1, 5)\n'
            ']\n'
            'write(work("t"))\n'
            'write(addd(7))\n'
        ),
        min_native=0, min_compiled=0, expect_rc=0,
        must_stdout=["1:5\n", "7:2\n"],
        desc="callee with default parameters declines (exact-arity and default paths)",
    ),
    dict(
        name="call_arity_mismatch_at_source_error",
        src=(
            'func one(x) -> str: [\n'
            '    <~ str.upper(x)\n'
            ']\n'
            'func good(s) -> str: [\n'
            '    <~ one(s)\n'
            ']\n'
            'func bad(s) -> str: [\n'
            '    <~ one(s, s)\n'
            ']\n'
            'write(good("hi"))\n'
            'try: [ write(bad("x")) ] catch e: [ write("caught:" + e) ]\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["HI\n", "caught:wrong number of arguments\n"],
        desc="arity-mismatched call site declines; exact VM error; sibling caller stays native",
    ),
    dict(
        name="call_callee_with_user_call_inside_declines",
        src=(
            'func base(s) -> str: [\n'
            '    <~ str.upper(s)\n'
            ']\n'
            'func middle(s) -> str: [\n'
            '    <~ base(s) + "!"\n'
            ']\n'
            'func work(s) -> str: [\n'
            '    <~ middle(s)\n'
            ']\n'
            'write(work("hi"))\n'
        ),
        min_native=0, min_compiled=0, expect_rc=0,
        must_stdout=["HI!\n"],
        desc="callee containing a user call declines in 5a (no nested expansion)",
    ),
    dict(
        name="call_callee_unsupported_types_decline",
        src=(
            'func mixint(a, b) -> int: [\n'
            '    <~ a + b\n'
            ']\n'
            'func work(s, n) -> str: [\n'
            '    <~ str.from(mixint(n, 2))\n'
            ']\n'
            'write(work("t", 4))\n'
        ),
        min_native=0, min_compiled=0, expect_rc=0,
        must_stdout=["6\n"],
        desc="callee body outside the SJIT typed subset declines to VM",
    ),
    # ── Stage 5b: function variables / inline caches ──────────────────────
    dict(
        name="call_param_two_helpers_alternate",
        src=(
            'func shout(s) -> str: [ <~ str.upper(s) + "!" ]\n'
            'func calm(s) -> str: [ <~ str.lower(s) + "." ]\n'
            'func apply(f, s) -> str: [\n'
            '    <~ f(s) + "?"\n'
            ']\n'
            'write(apply(shout, "hi"))\n'
            'write(apply(calm, "HI"))\n'
            'write(apply(shout, "yo"))\n'
            'write(apply(calm, "YO"))\n'
        ),
        min_native=4, min_compiled=2, expect_rc=0,
        must_stdout=["HI!?\n", "hi.?\n", "YO!?\n", "yo.?\n"],
        desc="Stage 5b: two helper identities -> two inline-cached specs, both reused",
    ),
    dict(
        name="call_param_single_helper_cached",
        src=(
            'func shout(s) -> str: [\n'
            '    letx t: str.upper(s)\n'
            '    <~ t + "!"\n'
            ']\n'
            'func apply(f, s) -> str: [\n'
            '    <~ f(s) + "?"\n'
            ']\n'
            'write(apply(shout, "a"))\n'
            'write(apply(shout, "bb"))\n'
            'write(apply(shout, "ccc"))\n'
        ),
        min_native=3, min_compiled=1, expect_rc=0,
        must_stdout=["A!?\n", "BB!?\n", "CCC!?\n"],
        desc="Stage 5b: same helper identity hits the cached spec (compiled=1)",
    ),
    dict(
        name="call_param_list_cow",
        src=(
            'func pushone(xs, tag) -> list: [\n'
            '    list.push(xs, tag)\n'
            '    <~ xs\n'
            ']\n'
            'func apply(f, tag) -> str: [\n'
            '    letx base: str.split("a,b", ",")\n'
            '    letx got: f(base, tag)\n'
            '    <~ str.join(base, ",") + "|" + str.join(got, ",")\n'
            ']\n'
            'write(apply(pushone, "z"))\n'
            'write(apply(pushone, "q"))\n'
        ),
        min_native=2, min_compiled=1, expect_rc=0,
        must_stdout=["a,b|a,b,z\n", "a,b|a,b,q\n"],
        desc="Stage 5b: value semantics/COW through a param-inlined list callee",
    ),
    dict(
        name="call_param_error_inside_callee_caught",
        src=(
            'func pop2(xs, tag) -> str: [\n'
            '    letx a: list.pop(xs)\n'
            '    letx b: list.pop(xs)\n'
            '    <~ a + b\n'
            ']\n'
            'func apply(f, s) -> str: [\n'
            '    letx xs: str.split(s, ",")\n'
            '    <~ f(xs, "t")\n'
            ']\n'
            'try: [ write("v:" + apply(pop2, "a,b,c")) ] catch e: [ write("e:" + e) ]\n'
            'try: [ write("v:" + apply(pop2, "a")) ] catch e: [ write("e:" + e) ]\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["v:cb\n", "e:list.pop() called on empty list\n"],
        desc="Stage 5b: error inside param-inlined callee caught with exact VM text",
    ),
    dict(
        name="call_param_error_inside_callee_uncaught",
        src=(
            'func pop2(xs, tag) -> str: [\n'
            '    letx a: list.pop(xs)\n'
            '    letx b: list.pop(xs)\n'
            '    <~ a + b\n'
            ']\n'
            'func apply(f, s) -> str: [\n'
            '    letx xs: str.split(s, ",")\n'
            '    <~ f(xs, "t")\n'
            ']\n'
            'write("v:" + apply(pop2, "a,b,c"))\n'
            'write("v:" + apply(pop2, "a"))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=1,
        must_stderr=["list.pop() called on empty list"],
        desc="Stage 5b: uncaught error inside param-inlined callee exact stderr incl. callee line:col",
    ),
    dict(
        name="call_param_nonleaf_callee_declines",
        src=(
            'func up(s) -> str: [ <~ str.upper(s) ]\n'
            'func loud(s) -> str: [ <~ up(s) + "!" ]\n'
            'func apply(f, s) -> str: [ <~ f(s) + "?" ]\n'
            'write(apply(loud, "hi"))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["HI!?\n"],
        desc="Stage 5b: helper containing a user call is non-leaf -> caller declines; loud itself native",
    ),
    dict(
        name="call_param_nonleaf_then_leaf_identity",
        src=(
            'func up(s) -> str: [ <~ str.upper(s) ]\n'
            'func loud(s) -> str: [ <~ up(s) + "!" ]\n'
            'func good(s) -> str: [ <~ str.lower(s) + "." ]\n'
            'func apply(f, s) -> str: [ <~ f(s) + "?" ]\n'
            'write(apply(loud, "AA"))\n'
            'write(apply(good, "BB"))\n'
            'write(apply(loud, "CC"))\n'
            'write(apply(good, "DD"))\n'
        ),
        min_native=4, min_compiled=2, min_deopt=1, expect_rc=0,
        must_stdout=["AA!?\n", "bb.?\n", "CC!?\n", "dd.?\n"],
        desc="Stage 5b: bad func identity is not cached as a bad sig; another identity compiles; later failure deopts",
    ),
    dict(
        name="call_param_closure_captured_native",
        src=(
            'func make_adder(k) -> func: [\n'
            '    <~ func(x) -> any: [ <~ str.from(k) + ":" + x ]\n'
            ']\n'
            'func apply(f, s) -> str: [ <~ f(s) ]\n'
            'letx add3: make_adder(3)\n'
            'write(apply(add3, "hi"))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["3:hi\n"],
        desc="Stage 5c: closure reading a captured factory parameter runs native through a function parameter",
    ),
    dict(
        name="call_param_alias_of_param_declines",
        src=(
            'func shout(s) -> str: [ <~ str.upper(s) + "!" ]\n'
            'func apply(f, s) -> str: [\n'
            '    letx g: f\n'
            '    <~ g(s) + "?"\n'
            ']\n'
            'write(apply(shout, "hi"))\n'
        ),
        min_native=0, min_compiled=0, expect_rc=0,
        must_stdout=["HI!?\n"],
        desc="Stage 5b: aliasing a function-valued parameter declines to VM",
    ),
    dict(
        name="call_param_used_as_value_declines",
        src=(
            'func shout(s) -> str: [ <~ str.upper(s) + "!" ]\n'
            'func pick(f, s) -> str: [\n'
            '    letx x: f\n'
            '    <~ x(s) + "?"\n'
            ']\n'
            'write(pick(shout, "hi"))\n'
        ),
        min_native=0, min_compiled=0, expect_rc=0,
        must_stdout=["HI!?\n"],
        desc="Stage 5b: using a function-valued parameter as a value (letx x: f) declines",
    ),
    dict(
        name="call_param_wrong_arity_runtime_error",
        src=(
            'func two(s, t) -> str: [ <~ str.upper(s) + t ]\n'
            'func apply(f, s) -> str: [ <~ f(s) + "?" ]\n'
            'write(apply(two, "hi"))\n'
        ),
        min_native=0, min_compiled=0, expect_rc=1,
        must_stderr=["wrong number of arguments"],
        desc="Stage 5b: helper arity mismatch at runtime -> decline, exact VM error",
    ),
    dict(
        name="call_param_nonfunc_error",
        src=(
            'letx TAG: "!"\n'
            'func apply(f, s) -> str: [ <~ f(s) + "?" ]\n'
            'write(apply(TAG, "hi"))\n'
        ),
        min_native=0, min_compiled=0, expect_rc=1,
        must_stderr=["call target is not a function"],
        desc="Stage 5b: non-function passed to a param-called caller -> exact VM error",
    ),
    dict(
        name="call_param_lru_nine_helpers",
        src=(
            'func h1(s) -> str: [ <~ s + "1" ]\n'
            'func h2(s) -> str: [ <~ s + "2" ]\n'
            'func h3(s) -> str: [ <~ s + "3" ]\n'
            'func h4(s) -> str: [ <~ s + "4" ]\n'
            'func h5(s) -> str: [ <~ s + "5" ]\n'
            'func h6(s) -> str: [ <~ s + "6" ]\n'
            'func h7(s) -> str: [ <~ s + "7" ]\n'
            'func h8(s) -> str: [ <~ s + "8" ]\n'
            'func h9(s) -> str: [ <~ s + "9" ]\n'
            'func apply(f, s) -> str: [ <~ f(s) ]\n'
            'write(apply(h1, "x"))\n'
            'write(apply(h2, "x"))\n'
            'write(apply(h3, "x"))\n'
            'write(apply(h4, "x"))\n'
            'write(apply(h5, "x"))\n'
            'write(apply(h6, "x"))\n'
            'write(apply(h7, "x"))\n'
            'write(apply(h8, "x"))\n'
            'write(apply(h9, "x"))\n'
            'write(apply(h1, "y"))\n'
        ),
        min_native=10, min_compiled=10, expect_rc=0,
        must_stdout=["x1\n", "x9\n", "y1\n"],
        desc="Stage 5b: >8 helper identities exercise LRU spec eviction and recompile",
    ),
    dict(
        name="call_alias_rebind_deopts",
        src=(
            'func shout(s) -> str: [ <~ str.upper(s) + "!" ]\n'
            'func calm(s) -> str: [ <~ str.lower(s) + "." ]\n'
            'func work(s) -> str: [\n'
            '    letx f: shout\n'
            '    <~ f(s)\n'
            ']\n'
            'write(work("HI"))\n'
            'shout = calm\n'
            'write(work("HI"))\n'
            'write(work("Yo"))\n'
        ),
        min_native=1, min_compiled=1, min_deopt=2, expect_rc=0,
        must_stdout=["HI!\n", "hi.\n", "yo.\n"],
        desc="Stage 5b: alias env binding rebound -> entry requirement deopts; VM follows live binding",
    ),
    dict(
        name="call_alias_two_aliases",
        src=(
            'func shout(s) -> str: [ <~ str.upper(s) ]\n'
            'func calm(s) -> str: [ <~ str.lower(s) ]\n'
            'func work(s) -> str: [\n'
            '    letx a: shout\n'
            '    letx b: calm\n'
            '    <~ a(s) + "/" + b(s) + "/" + a(s)\n'
            ']\n'
            'write(work("Hi"))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["HI/hi/HI\n"],
        desc="Stage 5b: two letx aliases, nested argument call a(s) inlined",
    ),
    dict(
        name="call_alias_reassigned_declines",
        src=(
            'func shout(s) -> str: [ <~ str.upper(s) ]\n'
            'func calm(s) -> str: [ <~ str.lower(s) ]\n'
            'func work(s) -> str: [\n'
            '    letx f: shout\n'
            '    f = calm\n'
            '    <~ f(s)\n'
            ']\n'
            'write(work("Hi"))\n'
        ),
        min_native=0, min_compiled=0, expect_rc=0,
        must_stdout=["hi\n"],
        desc="Stage 5b: assigning to a letx function alias declines the caller to VM",
    ),
    dict(
        name="call_alias_nonfunction_declines",
        src=(
            'letx TAG: "!"\n'
            'func work(s) -> str: [\n'
            '    letx f: TAG\n'
            '    <~ f + s\n'
            ']\n'
            'write(work("hi"))\n'
        ),
        min_native=0, min_compiled=0, expect_rc=0,
        must_stdout=["!hi\n"],
        desc="Stage 5b: letx alias RHS not a function declines to VM",
    ),
    dict(
        name="call_alias_nonleaf_callee_declines",
        src=(
            'func up(s) -> str: [ <~ str.upper(s) ]\n'
            'func loud(s) -> str: [ <~ up(s) + "!" ]\n'
            'func work(s) -> str: [\n'
            '    letx f: loud\n'
            '    <~ f(s)\n'
            ']\n'
            'write(work("hi"))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["HI!\n"],
        desc="Stage 5b: alias to non-leaf function declines work; loud itself native",
    ),    # -- Stage 5c: closures and captured variables -------------------------
    dict(
        name="call_capture_module_read",
        src=(
            'letx g: 11\n'
            'func readg(tag) -> int: [ <~ g ]\n'
            'write(readg("a"))\n'
            'write(readg("b"))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["11\n"],
        desc="Stage 5c: function reads a module-level captured int",
    ),
    dict(
        name="call_capture_module_write",
        src=(
            'letx c: 0\n'
            'func setc(v) -> int: [\n'
            '    c = v\n'
            '    <~ c\n'
            ']\n'
            'write(setc(4))\n'
            'write(setc(9))\n'
            'write(c)\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["4\n", "9\n", "9\n"],
        desc="Stage 5c: function assigns a module-level captured int; outer sees it",
    ),
    dict(
        name="call_capture_shared_two_funcs",
        src=(
            'letx log: ""\n'
            'func add(x) -> str: [\n'
            '    log = log + x\n'
            '    <~ log\n'
            ']\n'
            'func get() -> str: [ <~ log ]\n'
            'write(add("a"))\n'
            'write(add("b"))\n'
            'write(get())\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["a\n", "ab\n", "ab\n"],
        desc="Stage 5c: two functions share one captured module string",
    ),
    dict(
        name="call_capture_scalar_types",
        src=(
            'letx sf: 1.5\n'
            'letx sb: true\n'
            'letx ss: "x"\n'
            'func showf() -> float: [ <~ sf ]\n'
            'func showb() -> bool: [ <~ sb ]\n'
            'func shows() -> str: [ <~ ss ]\n'
            'write(showf())\n'
            'write(showb())\n'
            'write(shows())\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["1.5\n", "true\n", "x\n"],
        desc="Stage 5c: captured float, bool and string read natively",
    ),
    dict(
        name="call_capture_list_len_allowed",
        src=(
            'letx xs: /[1, 2, 3]\n'
            'func sz() -> int: [ <~ len(xs) ]\n'
            'letx m: #{"a": 1, "b": 2}\n'
            'func hasa() -> bool: [ <~ map.has(m, "a") ]\n'
            'func keys() -> list: [ <~ map.keys(m) ]\n'
            'write(sz())\n'
            'write(hasa())\n'
            'write(keys())\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["3\n", "true\n", "[\"a\", \"b\"]\n"],
        desc="Stage 5c: locked captured list/map allow len, map.has, map.keys",
    ),
    dict(
        name="call_capture_list_push_declines",
        src=(
            'letx xs: /[1]\n'
            'func addone() -> int: [\n'
            '    list.push(xs, 2)\n'
            '    <~ len(xs)\n'
            ']\n'
            'write(addone())\n'
            'write(xs)\n'
        ),
        min_native=0, min_compiled=0, expect_rc=0,
        must_stdout=["2\n", "[1, 2]\n"],
        desc="Stage 5c: typed list.push on a locked captured list declines to VM",
    ),
    dict(
        name="call_capture_list_reassign_unlock",
        src=(
            'letx xs: /[1]\n'
            'func reset() -> int: [\n'
            '    xs = /[5, 6]\n'
            '    <~ list.first(xs)\n'
            ']\n'
            'write(reset())\n'
            'write(xs)\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["5\n", "[5, 6]\n"],
        desc="Stage 5c: assigning a fresh typed literal unlocks a captured list, exported at exit",
    ),
    dict(
        name="call_capture_closure_direct_call",
        src=(
            'func make_adder(k) -> func: [\n'
            '    <~ func(x) -> str: [ <~ str.from(k) + ":" + x ]\n'
            ']\n'
            'letx add7: make_adder(7)\n'
            'write(add7("hi"))\n'
            'write(add7("yo"))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["7:hi\n", "7:yo\n"],
        desc="Stage 5c: closure called directly captures the factory parameter via its own env",
    ),
    dict(
        name="call_capture_inlined_direct_closure",
        src=(
            'func make_adder(k) -> func: [\n'
            '    <~ func(x) -> str: [ <~ str.from(k) + ":" + x ]\n'
            ']\n'
            'letx add5: make_adder(5)\n'
            'func run(s) -> str: [ <~ add5(s) + "!" ]\n'
            'write(run("a"))\n'
            'write(run("b"))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["5:a!\n", "5:b!\n"],
        desc="Stage 5c: inlined direct call to a closure resolves its capture in the callee env",
    ),
    dict(
        name="call_capture_inlined_alias_closure",
        src=(
            'func make_adder(k) -> func: [\n'
            '    <~ func(x) -> str: [ <~ str.from(k) + ":" + x ]\n'
            ']\n'
            'letx add4: make_adder(4)\n'
            'func run(s) -> str: [\n'
            '    letx g: add4\n'
            '    <~ g(s) + "?"\n'
            ']\n'
            'write(run("z"))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["4:z?\n"],
        desc="Stage 5c: letx alias to a closure inlines it with the callee closure env",
    ),
    dict(
        name="call_capture_param_closure_module_var",
        src=(
            'letx pre: ">"\n'
            'func make_wrap(k) -> func: [\n'
            '    <~ func(x) -> str: [ <~ pre + str.from(k) + x ]\n'
            ']\n'
            'func apply(f, s) -> str: [ <~ f(s) ]\n'
            'letx w: make_wrap(2)\n'
            'write(apply(w, "z"))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=[">2z\n"],
        desc="Stage 5c: inlined closure param reads both its factory param and a module var",
    ),
    dict(
        name="call_capture_rebind_deopt",
        src=(
            'func make_adder(k) -> func: [\n'
            '    <~ func(x) -> str: [ <~ str.from(k) + ":" + x ]\n'
            ']\n'
            'letx addx: make_adder(1)\n'
            'func run(s) -> str: [\n'
            '    letx g: addx\n'
            '    <~ g(s)\n'
            ']\n'
            'write(run("a"))\n'
            'addx = make_adder(2)\n'
            'write(run("a"))\n'
        ),
        min_native=1, min_compiled=1, min_deopt=1, expect_rc=0,
        must_stdout=["1:a\n", "2:a\n"],
        desc="Stage 5c: rebound closure identity (closure_env) deopts the alias caller",
    ),
    dict(
        name="call_capture_shadowed_by_letx",
        src=(
            'letx v: 5\n'
            'func work(tag) -> int: [\n'
            '    letx v: 9\n'
            '    <~ v\n'
            ']\n'
            'write(work("x"))\n'
            'write(v)\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["9\n", "5\n"],
        desc="Stage 5c: body letx shadows a captured name; the outer binding is untouched",
    ),
    dict(
        name="call_capture_write_error_caught",
        src=(
            'letx c: 0\n'
            'func boom() -> int: [\n'
            '    c = 77\n'
            '    letx xs: /[1]\n'
            '    <~ xs[4]\n'
            ']\n'
            'letx got: 0\n'
            'try: [ write(boom()) ] catch e: [ got = 1 ]\n'
            'write(c)\n'
            'write(got)\n'
        ),
        min_native=0, min_compiled=1, expect_rc=0,
        must_stdout=["77\n", "1\n"],
        desc="Stage 5c: captured write before a native error is exported on the error path",
    ),
    dict(
        name="call_capture_over_limit_declines",
        src=(
            ''.join('letx a%d: "%s"\n' % (i, chr(97 + i)) for i in range(17)) +
            'func cat() -> str: [ <~ ' +
            ' + '.join('a%d' % i for i in range(17)) + ' ]\n' +
            'write(cat())\n'
        ),
        min_native=0, min_compiled=0, expect_rc=0,
        must_stdout=["abcdefghijklmnopq\n"],
        desc="Stage 5c: more than 16 captures declines the function to VM",
    ),
    dict(
        name="call_capture_func_value_declines",
        src=(
            'letx hook: func(x) -> str: [ <~ x ]\n'
            'func getf() -> func: [ <~ hook ]\n'
            'write(type(getf()))\n'
        ),
        min_native=0, min_compiled=0, expect_rc=0,
        must_stdout=["func\n"],
        desc="Stage 5c: reading a captured function value as data declines to VM",
    ),
    dict(
        name="call_capture_alias_same_slot_read",
        src=(
            'letx g: "a"\n'
            'func make_adder(k) -> func: [\n'
            '    <~ func(x) -> str: [\n'
            '        g = g + x\n'
            '        <~ str.from(k) + ":" + g\n'
            '    ]\n'
            ']\n'
            'letx add1: make_adder(1)\n'
            'func run(x) -> str: [\n'
            '    letx f: add1\n'
            '    letx a: g\n'
            '    letx b: f(x)\n'
            '    letx c: g\n'
            '    <~ a + "|" + c + "|" + b\n'
            ']\n'
            'write(run("x"))\n'
            'write(g)\n'
        ),
        min_native=1, min_compiled=1, min_deopt=1, expect_rc=0,
        must_stdout=["a|ax|1:ax\n", "ax\n"],
        desc="Stage 5c: same module binding seen through two capenvs aliases one slot -> deopts to VM",
    ),
    dict(
        name="call_capture_alias_same_slot_write_order",
        src=(
            'letx g: "a"\n'
            'func make_logger(p) -> func: [\n'
            '    <~ func(x) -> str: [\n'
            '        g = "inner"\n'
            '        <~ g + x\n'
            '    ]\n'
            ']\n'
            'letx lg: make_logger("p")\n'
            'func run(x) -> str: [\n'
            '    letx f: lg\n'
            '    g = "outer1"\n'
            '    letx b: f(x)\n'
            '    g = "outer2"\n'
            '    <~ b + "|" + g\n'
            ']\n'
            'write(run("x"))\n'
            'write(g)\n'
        ),
        min_native=1, min_compiled=1, min_deopt=1, expect_rc=0,
        must_stdout=["innerx|outer2\n", "outer2\n"],
        desc="Stage 5c: aliased capture write-back order is program order (deopts rather than exporting by index)",
    ),
    # ── Stage 6a: compile-time ownership (JIT-declined bodies go SJIT/VM
    #    directly, skipping the per-call JIT probe) ─────────────────────────
    dict(
        name="owner_jit_declined_sjit_straight_entry",
        src=(
            'func greet(s) -> str: [\n'
            '    <~ "hi " + s\n'
            ']\n'
            'func work(s) -> str: [\n'
            '    letx i: 0\n'
            '    letx acc: ""\n'
            '    cycle while i <| 2: [\n'
            '        acc = acc + s\n'
            '        i = i + 1\n'
            '    ]\n'
            '    <~ acc\n'
            ']\n'
            'func make_adder(k) -> func: [\n'
            '    <~ func(x) -> str: [ <~ str.from(k) + ":" + x ]\n'
            ']\n'
            'letx add9: make_adder(9)\n'
            'func runcap(s) -> str: [\n'
            '    letx f: add9\n'
            '    <~ f(s)\n'
            ']\n'
            'write(greet("a"))\n'
            'write(work("b"))\n'
            'write(runcap("c"))\n'
        ),
        min_native=2, min_compiled=2, expect_rc=0,
        must_stdout=["hi a\n", "bb\n", "9:c\n"],
        desc="Stage 6a: JIT-declined string/capture functions are SJIT-owned (straight entry); loop body falls to VM; 3-way identical",
    ),
    # ── Stage 6b: whole-loop native (loop site) ──────────────────────────
    dict(
        name="loop_string_counter_native",
        src=(
            'letx i: 0\n'
            'letx s: ""\n'
            'cycle while i <| 5: [\n'
            '    s = str.upper(s) + "a"\n'
            '    i = i + 1\n'
            ']\n'
            'write(s)\n'
            'write(i)\n'
        ),
        min_native=1, min_compiled=1, expect_declined=0, expect_rc=0,
        must_stdout=["AAAAa\n", "5\n"],
        desc="Stage 6b/6d: non-self str concat + int counter loop stays native (self-concat declines)",
    ),
    dict(
        name="loop_list_push_inlined_call",
        src=(
            'func tag(s) -> str: [\n'
            '    <~ "[" + s + "]"\n'
            ']\n'
            'letx xs: /[]\n'
            'letx i: 0\n'
            'cycle while i <| 4: [\n'
            '    list.push(xs, tag("x"))\n'
            '    i = i + 1\n'
            ']\n'
            'write(str.join(xs, ","))\n'
            'write(list.len(xs))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["[x],[x],[x],[x]\n", "4\n"],
        desc="Stage 6b: list push loop with an inlined direct call",
    ),
    dict(
        name="loop_map_if_else_update",
        src=(
            'letx m: #{"a": 0, "b": 0}\n'
            'letx i: 0\n'
            'cycle while i <| 3: [\n'
            '    if i == 1: [\n'
            '        m["a"] = m["a"] + 10\n'
            '    ] else: [\n'
            '        m["b"] = m["b"] + 1\n'
            '    ]\n'
            '    i = i + 1\n'
            ']\n'
            'write(m["a"])\n'
            'write(m["b"])\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["10\n", "2\n"],
        desc="Stage 6b: tracked map updated inside if/else (branch snapshot join)",
    ),
    dict(
        name="loop_map_if_no_else",
        src=(
            'letx m: #{"a": 0}\n'
            'letx i: 0\n'
            'cycle while i <| 3: [\n'
            '    if i == 1: [\n'
            '        m["a"] = m["a"] + 10\n'
            '    ]\n'
            '    i = i + 1\n'
            ']\n'
            'write(m["a"])\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["10\n"],
        desc="Stage 6b: tracked map updated inside if without else",
    ),
    dict(
        name="loop_break_continue_letx",
        src=(
            'letx s: ""\n'
            'letx i: 0\n'
            'cycle while i <| 10: [\n'
            '    i = i + 1\n'
            '    if i == 3: [ continue ]\n'
            '    if i == 6: [ break ]\n'
            '    letx piece: "x"\n'
            '    s = str.upper(s) + piece\n'
            ']\n'
            'write(s)\n'
            'write(i)\n'
        ),
        min_native=1, min_compiled=1, expect_declined=0, expect_rc=0,
        must_stdout=["XXXx\n", "6\n"],
        desc="Stage 6b/6d: break/continue and fresh body letx inside the native loop (non-self concat)",
    ),
    dict(
        name="loop_in_function_called_twice",
        src=(
            'func f(n) -> str: [\n'
            '    letx i: 0\n'
            '    letx s: ""\n'
            '    cycle while i <| n: [\n'
            '        s = str.upper(s) + "z"\n'
            '        i = i + 1\n'
            '    ]\n'
            '    <~ s\n'
            ']\n'
            'write(f(2))\n'
            'write(f(3))\n'
        ),
        min_native=2, min_compiled=1, expect_declined=0, expect_rc=0,
        must_stdout=["Zz\n", "ZZz\n"],
        desc="Stage 6b/6d: loop inside a function body; one compiled loop spec reused (non-self concat)",
    ),
    dict(
        name="loop_decline_type_change",
        src=(
            'letx x: 1\n'
            'letx i: 0\n'
            'cycle while i <| 4: [\n'
            '    if i == 1: [ x = "s" ]\n'
            '    i = i + 1\n'
            ']\n'
            'write(x)\n'
        ),
        min_native=0, expect_rc=0,
        must_stdout=["s\n"],
        desc="Stage 6b: loop variable changing type is declined to the VM (whole loop)",
    ),
    dict(
        name="loop_decline_nested_try_return",
        src=(
            'letx i: 0\n'
            'cycle while i <| 3: [\n'
            '    cycle while i <| 3: [ i = i + 1 ]\n'
            '    i = i + 1\n'
            ']\n'
            'write(i)\n'
            'letx j: 0\n'
            'cycle while j <| 2: [\n'
            '    try: [ j = j + 1 ] catch e: [ j = 9 ]\n'
            ']\n'
            'write(j)\n'
            'func g() -> int: [\n'
            '    letx k: 0\n'
            '    cycle while k <| 3: [\n'
            '        k = k + 1\n'
            '        if k == 2: [ <~ 7 ]\n'
            '    ]\n'
            '    <~ k\n'
            ']\n'
            'write(g())\n'
        ),
        min_native=0, expect_rc=0,
        must_stdout=["4\n2\n7\n"],
        desc="Stage 6b: nested loop, try/catch and return-in-loop shapes are declined at compile time",
    ),
    dict(
        name="loop_guard_fail_second_entry_map_keys",
        src=(
            'func run(m) -> int: [\n'
            '    letx i: 0\n'
            '    cycle while i <| 2: [\n'
            '        m["a"] = m["a"] + 1\n'
            '        i = i + 1\n'
            '    ]\n'
            '    <~ m["a"]\n'
            ']\n'
            'letx m1: #{"a": 0}\n'
            'letx m2: #{"a": 0, "b": 5}\n'
            'write(run(m1))\n'
            'write(run(m2))\n'
        ),
        min_native=2, expect_rc=0,
        must_stdout=["2\n", "2\n"],
        desc="Stage 6b: re-entry with a differently keyed map re-guards (new spec or VM) with identical output",
    ),
    dict(
        name="loop_map_key_change_declined",
        src=(
            'letx m: #{"a": 0}\n'
            'letx i: 0\n'
            'cycle while i <| 3: [\n'
            '    m["b"] = i\n'
            '    i = i + 1\n'
            ']\n'
            'write(m["a"])\n'
            'write(m["b"])\n'
        ),
        min_native=0, expect_rc=0,
        must_stdout=["0\n", "2\n"],
        desc="Stage 6b: tracked map key-set change inside the loop is declined (guard/snapshot)",
    ),
    dict(
        name="loop_string_index_self_concat",
        src=(
            'letx words: /["ab", "cd"]\n'
            'letx i: 0\n'
            'letx out: ""\n'
            'cycle while i <| list.len(words): [\n'
            '    letx w: words[i]\n'
            '    out = out + str.upper(w) + "-"\n'
            '    i = i + 1\n'
            ']\n'
            'write(out)\n'
        ),
        min_native=0, min_compiled=0, expect_declined=1, expect_rc=0,
        must_stdout=["AB-CD-\n"],
        desc="Stage 6d: chained self-concat `out = out + ... + ...` declines to VM",
    ),
    dict(
        name="loop_typed_list_read_native",
        src=(
            'letx words: /["ab", "cd"]\n'
            'letx i: 0\n'
            'letx total: 0\n'
            'letx last: ""\n'
            'cycle while i <| list.len(words): [\n'
            '    letx w: words[i]\n'
            '    last = str.upper(w) + "-"\n'
            '    if str.len(w) == 2: [ total = total + 1 ]\n'
            '    i = i + 1\n'
            ']\n'
            'write(total)\n'
            'write(last)\n'
        ),
        min_native=1, min_compiled=1, expect_declined=0, expect_rc=0,
        must_stdout=["2\n", "CD-\n"],
        desc="Stage 6b: loop condition calls list.len; body reads typed list element (non-self concat forces JIT decline)",
    ),
    # ── Stage 6d: self-concat string loops decline (VM OP_APPEND path) ──
    dict(
        name="loop_self_concat_direct_declined",
        src=(
            'letx s: "a"\n'
            'letx i: 0\n'
            'cycle while i <| 5: [\n'
            '    s = s + "b"\n'
            '    i = i + 1\n'
            ']\n'
            'write(s)\n'
        ),
        min_native=0, min_compiled=0, expect_declined=1, expect_rc=0,
        must_stdout=["abbbbb\n"],
        desc="Stage 6d: growing `s = s + R` loop declines so VM uses OP_APPEND",
    ),
    dict(
        name="loop_self_concat_branch_declined",
        src=(
            'letx s: "a"\n'
            'letx i: 0\n'
            'cycle while i <| 5: [\n'
            '    if i == 2: [ s = s + "x" ]\n'
            '    i = i + 1\n'
            ']\n'
            'write(s)\n'
        ),
        min_native=0, min_compiled=0, expect_declined=1, expect_rc=0,
        must_stdout=["ax\n"],
        desc="Stage 6d: self-concat inside a branch still declines the whole loop",
    ),
    dict(
        name="loop_self_concat_prepend_declined",
        src=(
            'letx s: "a"\n'
            'letx i: 0\n'
            'cycle while i <| 4: [\n'
            '    s = "x" + s\n'
            '    i = i + 1\n'
            ']\n'
            'write(s)\n'
        ),
        min_native=0, min_compiled=0, expect_declined=1, expect_rc=0,
        must_stdout=["xxxxa\n"],
        desc="Stage 6d: prepend self-concat (`x + s`) also declines",
    ),
    dict(
        name="loop_self_concat_chain_declined",
        src=(
            'letx s: "a"\n'
            'letx i: 0\n'
            'cycle while i <| 4: [\n'
            '    s = s + "a" + "b"\n'
            '    i = i + 1\n'
            ']\n'
            'write(s)\n'
        ),
        min_native=0, min_compiled=0, expect_declined=1, expect_rc=0,
        must_stdout=["aabababab\n"],
        desc="Stage 6d: self-concat as any leaf of the `+` spine declines",
    ),
    dict(
        name="loop_call_concat_not_self_stays_native",
        src=(
            'letx s: "ab"\n'
            'letx i: 0\n'
            'cycle while i <| 4: [\n'
            '    s = str.upper(s) + "!"\n'
            '    i = i + 1\n'
            ']\n'
            'write(s)\n'
        ),
        min_native=1, min_compiled=1, expect_declined=0, expect_rc=0,
        must_stdout=["AB!!!!\n"],
        desc="Stage 6d: `s = str.upper(s) + x` is not a bare self-concat; stays native",
    ),
    dict(
        name="loop_int_counter_not_declined_native",
        src=(
            'letx n: 0\n'
            'letx s: "ab"\n'
            'letx i: 0\n'
            'cycle while i <| 5: [\n'
            '    n = n + 1\n'
            '    s = str.upper(s) + "!"\n'
            '    i = i + 1\n'
            ']\n'
            'write(n)\n'
            'write(s)\n'
        ),
        min_native=1, min_compiled=1, expect_declined=0, expect_rc=0,
        must_stdout=["5\n", "AB!!!!!\n"],
        desc="Stage 6d: int `n = n + 1` in the loop is not declined; non-self string concat makes SJIT run (JIT declines)",
    ),
    # ── Polish 1: JIT runtime call-prep fallback chains into SJIT ──
    dict(
        name="loop_jit_runtime_fallback_list_push",
        src=(
            'letx xs: /[]\n'
            'letx i: 0\n'
            'cycle while i <| 100: [\n'
            '    list.push(xs, i)\n'
            '    i = i + 1\n'
            ']\n'
            'write(list.len(xs))\n'
        ),
        min_native=1, min_compiled=1, expect_declined=0, expect_rc=0,
        must_stdout=["100\n"],
        desc="Polish 1: JIT loop builds but runtime call prep falls back; chained SJIT site runs native",
    ),
    dict(
        name="loop_jit_runtime_fallback_pop",
        src=(
            'letx xs: /[1, 2, 3]\n'
            'letx i: 0\n'
            'cycle while i <| 20: [\n'
            '    list.push(xs, i)\n'
            '    list.pop(xs)\n'
            '    i = i + 1\n'
            ']\n'
            'write(list.len(xs))\n'
        ),
        min_native=1, min_compiled=1, expect_declined=0, expect_rc=0,
        must_stdout=["3\n"],
        desc="Polish 1: list.push/list.pop int loop falls back from JIT to native SJIT",
    ),
    dict(
        name="loop_jit_runtime_fallback_builtin",
        src=(
            'letx s: ""\n'
            'letx i: 0\n'
            'cycle while i <| 3: [\n'
            '    s = str.upper(s) + str.from(i)\n'
            '    i = i + 1\n'
            ']\n'
            'write(s)\n'
        ),
        min_native=1, min_compiled=1, expect_declined=0, expect_rc=0,
        must_stdout=["012\n"],
        desc="Polish 1: loop with a JIT-unpreparable runtime call still reaches native SJIT",
    ),
    dict(
        name="loop_jit_runtime_fallback_reentry",
        src=(
            'letx total: 0\n'
            'letx k: 0\n'
            'cycle while k <| 2: [\n'
            '    letx xs: /[]\n'
            '    letx i: 0\n'
            '    cycle while i <| 5: [\n'
            '        list.push(xs, i)\n'
            '        i = i + 1\n'
            '    ]\n'
            '    total = total + list.len(xs)\n'
            '    k = k + 1\n'
            ']\n'
            'write(total)\n'
        ),
        min_native=2, min_compiled=1, expect_declined=0, expect_rc=0,
        must_stdout=["10\n"],
        desc="Polish 1: chained SJIT site is entered twice from the same JIT fallback loop",
    ),
    # ── Polish 2: short-circuit and/or in SJIT function and loop sites ──
    dict(
        name="logic_fn_and_or_native",
        src=(
            'func f(s) -> str: [\n'
            '    if len(s) |> 0 and len(s) <| 5: [ <~ str.trim(s) ]\n'
            '    <~ "edge"\n'
            ']\n'
            'func g(s) -> str: [\n'
            '    if len(s) == 0 or len(s) |> 5: [ <~ "edge" ]\n'
            '    <~ str.trim(s)\n'
            ']\n'
            'write(f(" hi "))\n'
            'write(f("toolong"))\n'
            'write(g("") )\n'
            'write(g(" yo "))\n'
        ),
        min_native=4, min_compiled=2, expect_declined=0, expect_rc=0,
        must_stdout=["hi\n", "edge\n", "edge\n", "yo\n"],
        desc="Polish 2: and/or conditions in SJIT function bodies run native",
    ),
    dict(
        name="logic_fn_short_circuit_skip",
        src=(
            'func f(tag) -> str: [\n'
            '    letx xs: /[5]\n'
            '    if len(xs) |> 0 or xs[5] == 1: [ tag = tag + "!" ]\n'
            '    if len(xs) == 0 and xs[5] == 1: [ tag = "bad" ]\n'
            '    <~ tag\n'
            ']\n'
            'write(f("ok"))\n'
        ),
        min_native=1, min_compiled=1, expect_declined=0, expect_rc=0,
        must_stdout=["ok!\n"],
        desc="Polish 2: or true / and false skip the out-of-range RHS in a native SJIT function",
    ),
    dict(
        name="logic_fn_short_circuit_error",
        src=(
            'func f(tag) -> str: [\n'
            '    letx xs: /[5]\n'
            '    if len(xs) |> 0 and xs[5] == 1: [ <~ "bad" ]\n'
            '    <~ tag\n'
            ']\n'
            'write(f("ok"))\n'
        ),
        min_native=0, min_compiled=1, expect_rc=1,
        must_stderr=["list index out of range"],
        desc="Polish 2: when the left side does not decide, the RHS runs and its error matches the VM",
    ),
    dict(
        name="logic_loop_sjit_values_native",
        src=(
            'letx s: ""\n'
            'letx i: 0\n'
            'letx n: 0\n'
            'cycle while i <| 6: [\n'
            '    letx a: (i == 0) or (i == 2)\n'
            '    letx b: (i == 1) and (i |> 0)\n'
            '    if a or b: [ n = n + 1 ]\n'
            '    s = str.upper(s) + "a"\n'
            '    i = i + 1\n'
            ']\n'
            'write(n)\n'
            'write(len(s))\n'
        ),
        min_native=1, min_compiled=1, expect_declined=0, expect_rc=0,
        must_stdout=["3\n", "6\n"],
        desc="Polish 2: nested/combined bool and/or values in a native SJIT loop (JIT declines string body)",
    ),
    dict(
        name="logic_loop_sjit_short_circuit",
        src=(
            'letx xs: /[5]\n'
            'letx s: ""\n'
            'letx i: 0\n'
            'letx n: 0\n'
            'cycle while i <| 1: [\n'
            '    letx a: len(xs) |> 0 or xs[5] == 1\n'
            '    letx b: len(xs) == 0 and xs[5] == 1\n'
            '    if a and not b: [ n = n + 1 ]\n'
            '    s = str.upper(s) + "a"\n'
            '    i = i + 1\n'
            ']\n'
            'write(n)\n'
            'write(s)\n'
        ),
        min_native=1, min_compiled=1, expect_declined=0, expect_rc=0,
        must_stdout=["1\n", "a\n"],
        desc="Polish 2: native SJIT loop skips the out-of-range RHS on deciding or/and",
    ),
    dict(
        name="logic_loop_sjit_eval_error",
        src=(
            'letx xs: /[5]\n'
            'letx s: ""\n'
            'letx i: 0\n'
            'letx n: 0\n'
            'cycle while i <| 2: [\n'
            '    letx ok: len(xs) |> 0 and xs[5] == 1\n'
            '    if ok: [ n = n + 1 ]\n'
            '    s = str.upper(s) + "a"\n'
            '    i = i + 1\n'
            ']\n'
            'write(n)\n'
        ),
        min_native=0, min_compiled=1, expect_rc=1,
        must_stderr=["list index out of range"],
        desc="Polish 2: native SJIT loop evaluates the RHS when needed and reports the exact VM error",
    ),

    # ── Polish 3: `cycle N` and `cycle each` SJIT loop sites ──────────────
    dict(
        name="p3_times_native_break_continue",
        src=(
            'letx s: ""\n'
            'letx i: 0\n'
            'letx n: 3\n'
            'cycle n: [\n'
            '    i = i + 1\n'
            '    if i == 2: [ continue ]\n'
            '    s = str.upper(s) + "a"\n'
            ']\n'
            'write(s)\n'
            'write(i)\n'
            'letx b: 0\n'
            'letx j: 0\n'
            'cycle 6: [\n'
            '    j = j + 1\n'
            '    if j == 2: [ continue ]\n'
            '    if j == 5: [ break ]\n'
            '    b = b + j\n'
            ']\n'
            'write(b)\n'
            'cycle 0: [ write("never") ]\n'
            'cycle -2: [ write("never") ]\n'
            'write("done")\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["Aa\n", "3\n", "8\n", "done\n"],
        desc="Polish 3: cycle N hidden counter, break/continue, zero/negative counts run native",
    ),
    dict(
        name="p3_times_float_count_parity",
        src=(
            'letx f: 3.0\n'
            'letx n: 0\n'
            'cycle f: [ n = n + 1 ]\n'
            'write(n)\n'
            'letx g: 0.0\n'
            'cycle g: [ write("never") ]\n'
            'write("after")\n'
        ),
        min_native=0, min_compiled=0, expect_rc=0,
        must_stdout=["3\n", "after\n"],
        desc="Polish 3: float cycle counts decline to the VM (same output)",
    ),
    dict(
        name="p3_times_string_count_error",
        src=(
            'letx s: "2"\n'
            'cycle s: [ write("no") ]\n'
        ),
        min_native=0, min_compiled=0, expect_rc=1,
        must_stderr=["type mismatch"],
        desc="Polish 3: string cycle count declines and reports the exact VM error",
    ),
    dict(
        name="p3_each_list_native",
        src=(
            'letx total: 0\n'
            'cycle each x in /[10, 20, 30]: [\n'
            '    total = total + x\n'
            ']\n'
            'write(total)\n'
            'letx si: 0\n'
            'letx sv: 0\n'
            'cycle each i, v in /[7, 8, 9]: [\n'
            '    si = si + i\n'
            '    sv = sv + v\n'
            ']\n'
            'write(si)\n'
            'write(sv)\n'
            'letx b: 0\n'
            'cycle each x in /[1, 2, 3, 4, 5]: [\n'
            '    if x == 2: [ continue ]\n'
            '    if x == 5: [ break ]\n'
            '    b = b + x\n'
            ']\n'
            'write(b)\n'
            'cycle each x in /[]: [ write("never") ]\n'
            'write("done")\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["60\n", "3\n", "24\n", "8\n", "done\n"],
        desc="Polish 3: cycle each over list literal, two-var index/value, break/continue, empty list",
    ),
    dict(
        name="p3_each_string_utf8_native",
        src=(
            'letx out: ""\n'
            'cycle each c in "héllo": [\n'
            '    out = str.upper(out) + c + "."\n'
            ']\n'
            'write(out)\n'
            'letx idxs: 0\n'
            'letx o2: ""\n'
            'cycle each i, c in "abé": [\n'
            '    idxs = idxs + i\n'
            '    o2 = str.upper(o2) + c\n'
            ']\n'
            'write(idxs)\n'
            'write(o2)\n'
            'letx u: ""\n'
            'cycle each c in "abcdef": [\n'
            '    if c == "b": [ continue ]\n'
            '    if c == "e": [ break ]\n'
            '    u = str.upper(u) + c\n'
            ']\n'
            'write(u)\n'
            'cycle each c in "": [ write("never") ]\n'
            'write("sdo")\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["H.é.L.L.o.\n", "3\n", "ABé\n", "ACd\n", "sdo\n"],
        desc="Polish 3: UTF-8 cycle each over strings (single/two-var, break/continue, empty)",
    ),
    dict(
        name="p3_each_captured_snapshot_native",
        src=(
            'letx xs: /[1, 2, 3]\n'
            'letx s: 0\n'
            'cycle each x in xs: [\n'
            '    s = s + x\n'
            '    list.push(xs, 9)\n'
            ']\n'
            'write(s)\n'
            'write(len(xs))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["6\n", "6\n"],
        desc="Polish 3: captured-list cycle each snapshots the iterator and COWs on mutation",
    ),
    dict(
        name="p3_each_scope_letx_native",
        src=(
            'letx xs: /["aa", "bb", "cc"]\n'
            'letx acc: 0\n'
            'cycle each x in xs: [\n'
            '    letx y: x\n'
            '    acc = acc + len(y)\n'
            ']\n'
            'write(acc)\n'
            'letx ns: /[1, 2, 3]\n'
            'letx mut: 0\n'
            'cycle each x in ns: [\n'
            '    letx z: x + 10\n'
            '    mut = mut + z\n'
            ']\n'
            'write(mut)\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["6\n", "36\n"],
        desc="Polish 3: fresh per-iteration body scope with letx locals in cycle each",
    ),
    dict(
        name="p3_each_declines_parity",
        src=(
            'letx m: #{ "a": 1, "b": 2 }\n'
            'letx n: 0\n'
            'cycle each k in m: [ n = n + 1 ]\n'
            'write(n)\n'
            'letx mixed: /[1, "a", 3]\n'
            'letx c: 0\n'
            'cycle each x in mixed: [ c = c + 1 ]\n'
            'write(c)\n'
            'letx items: /[1, 2, 3]\n'
            'letx t: 0\n'
            'cycle each @throttle x in items: [ t = t + x ]\n'
            'write(t)\n'
            'letx nested: /[/[1], /[2]]\n'
            'cycle each x in nested: [ write("no") ]\n'
            'write("after")\n'
        ),
        min_native=0, min_compiled=0, expect_rc=0,
        must_stdout=["2\n", "3\n", "6\n", "after\n"],
        desc="Polish 3: maps, mixed/nested lists and @throttle decline to the VM identically",
    ),
    dict(
        name="p3_each_error_inside_native",
        src=(
            'letx ys: /[7]\n'
            'letx acc: 0\n'
            'cycle each x in /[0, 1, 2]: [\n'
            '    acc = acc + ys[x]\n'
            ']\n'
            'write(acc)\n'
        ),
        min_native=0, min_compiled=1, expect_rc=1,
        must_stderr=["list index out of range"],
        desc="Polish 3: runtime error inside a native cycle each matches VM text and line:col",
    ),

    # ── Polish 4: `* / %`, float arithmetic, empty-map accumulator,
    #    branch `letx` (Findings 4, 5, 6) ───────────────────────────────────
    dict(
        name="p4_int_arith_native",
        src=(
            'letx m: #{}\n'
            'letx i: 0\n'
            'cycle while i <| 8: [\n'
            '    letx a: (i * 7) - 5\n'
            '    letx b: a / 3\n'
            '    letx c: b % 4\n'
            '    letx d: -c\n'
            '    m["v"] = d + i\n'
            '    i = i + 1\n'
            ']\n'
            'write(map.get(m, "v"))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["5\n"],
        desc="Finding 4: native int * / % and unary '-' in a loop",
    ),
    dict(
        name="p4_float_arith_native",
        src=(
            'letx m: #{}\n'
            'letx f: 0.5\n'
            'letx i: 0\n'
            'cycle while i <| 5: [\n'
            '    letx q: (f * 2.0 + i) / 4.0\n'
            '    f = q - 0.125\n'
            '    m["v"] = f\n'
            '    i = i + 1\n'
            ']\n'
            'write(map.get(m, "v"))\n'
            'write(f)\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["1.3046875\n", "1.3046875\n"],
        desc="Finding 4: native float/mixed arithmetic and formatting match VM",
    ),
    dict(
        name="p4_mixed_compare_native",
        src=(
            'letx m: #{}\n'
            'letx i: 0\n'
            'cycle while i <| 1: [\n'
            '    letx a: 2\n'
            '    letx b: 3.5\n'
            '    if a <| b: [ m["lt"] = 1 ] else: [ m["lt"] = 0 ]\n'
            '    if a |> b: [ m["gt"] = 1 ] else: [ m["gt"] = 0 ]\n'
            '    if a <= b: [ m["le"] = 1 ] else: [ m["le"] = 0 ]\n'
            '    if a == b: [ m["eq"] = 1 ] else: [ m["eq"] = 0 ]\n'
            '    if a != b: [ m["ne"] = 1 ] else: [ m["ne"] = 0 ]\n'
            '    if b == 3.5: [ m["feq"] = 1 ] else: [ m["feq"] = 0 ]\n'
            '    if b <| 2.0: [ m["flt"] = 1 ] else: [ m["flt"] = 0 ]\n'
            '    letx big: 9007199254740993\n'
            '    letx fl: 9007199254740992.0\n'
            '    if big == fl: [ m["beq"] = 1 ] else: [ m["beq"] = 0 ]\n'
            '    if big |> fl: [ m["bgt"] = 1 ] else: [ m["bgt"] = 0 ]\n'
            '    letx mx: 9223372036854775807\n'
            '    letx f2: 9223372036854775808.0\n'
            '    if mx <| f2: [ m["mlt"] = 1 ] else: [ m["mlt"] = 0 ]\n'
            '    if mx == f2: [ m["meq"] = 1 ] else: [ m["meq"] = 0 ]\n'
            '    i = i + 1\n'
            ']\n'
            'write(map.get(m, "lt"))\n'
            'write(map.get(m, "gt"))\n'
            'write(map.get(m, "le"))\n'
            'write(map.get(m, "eq"))\n'
            'write(map.get(m, "ne"))\n'
            'write(map.get(m, "feq"))\n'
            'write(map.get(m, "flt"))\n'
            'write(map.get(m, "beq"))\n'
            'write(map.get(m, "bgt"))\n'
            'write(map.get(m, "mlt"))\n'
            'write(map.get(m, "meq"))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["1\n", "0\n", "1\n", "0\n", "1\n", "1\n", "0\n",
                     "0\n", "1\n", "1\n", "0\n"],
        desc="Finding 4: float/float and exact mixed int/float compares native",
    ),
    dict(
        name="p4_err_add_overflow",
        src=(
            'letx m: #{}\n'
            'letx i: 9223372036854775807\n'
            'cycle while i |> 0: [\n'
            '    letx y: i + 1\n'
            '    m["v"] = y\n'
            '    i = i - 1\n'
            ']\n'
        ),
        min_native=0, min_compiled=1, expect_rc=1,
        must_stderr=["integer overflow in addition", "runtime:4:15"],
        desc="Finding 4: native add overflow raises exact VM message and line:col",
    ),
    dict(
        name="p4_err_sub_overflow",
        src=(
            'letx m: #{}\n'
            'letx i: -9223372036854775807\n'
            'cycle while i <| 0: [\n'
            '    letx y: i - 2\n'
            '    m["v"] = y\n'
            '    i = 1\n'
            ']\n'
        ),
        min_native=0, min_compiled=1, expect_rc=1,
        must_stderr=["integer overflow in subtraction", "runtime:4:15"],
        desc="Finding 4: native sub overflow raises exact VM message and line:col",
    ),
    dict(
        name="p4_err_mul_overflow",
        src=(
            'letx m: #{}\n'
            'letx i: 1\n'
            'cycle while i |> 0: [\n'
            '    letx big: 4611686018427387904\n'
            '    letx y: big * 4\n'
            '    m["v"] = y\n'
            '    i = 0\n'
            ']\n'
        ),
        min_native=0, min_compiled=1, expect_rc=1,
        must_stderr=["integer overflow in multiplication", "runtime:5:17"],
        desc="Finding 4: native mul overflow raises exact VM message and line:col",
    ),
    dict(
        name="p4_err_unary_neg_overflow",
        src=(
            'letx m: #{}\n'
            'letx i: 1\n'
            'cycle while i |> 0: [\n'
            '    letx mn: -9223372036854775807 - 1\n'
            '    letx y: -mn\n'
            '    m["v"] = y\n'
            '    i = 0\n'
            ']\n'
        ),
        min_native=0, min_compiled=1, expect_rc=1,
        must_stderr=["integer overflow in unary '-'", "runtime:5:13"],
        desc="Finding 4: native unary '-' overflow raises exact VM message",
    ),
    dict(
        name="p4_err_div_zero",
        src=(
            'letx m: #{}\n'
            'letx i: 1\n'
            'cycle while i |> 0: [\n'
            '    letx d: 0\n'
            '    letx y: i / d\n'
            '    m["v"] = y\n'
            '    i = 0\n'
            ']\n'
        ),
        min_native=0, min_compiled=1, expect_rc=1,
        must_stderr=["division by zero", "runtime:5:15"],
        desc="Finding 4: native integer division by zero matches VM",
    ),
    dict(
        name="p4_err_div_overflow",
        src=(
            'letx m: #{}\n'
            'letx i: 1\n'
            'cycle while i |> 0: [\n'
            '    letx mn: -9223372036854775807 - 1\n'
            '    letx d: 0 - 1\n'
            '    letx y: mn / d\n'
            '    m["v"] = y\n'
            '    i = 0\n'
            ']\n'
        ),
        min_native=0, min_compiled=1, expect_rc=1,
        must_stderr=["integer overflow in division", "runtime:6:16"],
        desc="Finding 4: native INT64_MIN / -1 raises exact VM overflow error",
    ),
    dict(
        name="p4_err_mod_zero",
        src=(
            'letx m: #{}\n'
            'letx i: 1\n'
            'cycle while i |> 0: [\n'
            '    letx d: 0\n'
            '    letx y: i % d\n'
            '    m["v"] = y\n'
            '    i = 0\n'
            ']\n'
        ),
        min_native=0, min_compiled=1, expect_rc=1,
        must_stderr=["modulo by zero", "runtime:5:15"],
        desc="Finding 4: native modulo by zero matches VM",
    ),
    dict(
        name="p4_err_mod_overflow",
        src=(
            'letx m: #{}\n'
            'letx i: 1\n'
            'cycle while i |> 0: [\n'
            '    letx mn: -9223372036854775807 - 1\n'
            '    letx d: 0 - 1\n'
            '    letx y: mn % d\n'
            '    m["v"] = y\n'
            '    i = 0\n'
            ']\n'
        ),
        min_native=0, min_compiled=1, expect_rc=1,
        must_stderr=["integer overflow in modulo", "runtime:6:16"],
        desc="Finding 4: native INT64_MIN % -1 raises exact VM overflow error",
    ),
    dict(
        name="p4_err_float_div_zero",
        src=(
            'letx m: #{}\n'
            'letx i: 1\n'
            'cycle while i |> 0: [\n'
            '    letx y: 5.0 / 0.0\n'
            '    m["v"] = y\n'
            '    i = 0\n'
            ']\n'
        ),
        min_native=0, min_compiled=1, expect_rc=1,
        must_stderr=["division by zero", "runtime:4:17"],
        desc="Finding 4: native float division by zero matches VM",
    ),
    dict(
        name="p4_float_mod_declines_parity",
        src=(
            'letx m: #{}\n'
            'letx i: 1\n'
            'cycle while i |> 0: [\n'
            '    letx y: 5.0 % 2\n'
            '    m["v"] = y\n'
            '    i = 0\n'
            ']\n'
        ),
        min_native=0, min_compiled=0, expect_rc=1,
        must_stderr=["'%' requires integers"],
        desc="Finding 4: float '%' declines to VM so the exact error is raised",
    ),
    dict(
        name="p4_empty_map_accumulator_native",
        src=(
            'letx m: #{}\n'
            'letx i: 0\n'
            'cycle while i <| 5: [\n'
            '    m["a"] = i\n'
            '    m["b"] = i * 2 + 1\n'
            '    i = i + 1\n'
            ']\n'
            'write(map.get(m, "a"))\n'
            'write(map.get(m, "b"))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["4\n", "9\n"],
        desc="Finding 5: empty-map accumulator loop now compiles and runs native",
    ),
    dict(
        name="p4_empty_map_growth_guard",
        src=(
            'letx m: #{ "a": 10 }\n'
            'letx i: 1\n'
            'cycle while i <| 5: [\n'
            '    letx old: map.get(m, "a")\n'
            '    m["a"] = old + i\n'
            '    m["k"] = i * 3\n'
            '    i = i + 1\n'
            ']\n'
            'write(map.get(m, "a"))\n'
            'write(map.get(m, "k"))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["20\n", "12\n"],
        desc="Finding 5: pre-existing key guard still fires when map grows",
    ),
    dict(
        name="p4_branch_letx_native",
        src=(
            'letx m: #{}\n'
            'letx outer: 100\n'
            'letx i: 0\n'
            'cycle while i <| 5: [\n'
            '    if i % 2 == 0: [\n'
            '        letx t: i * 3\n'
            '        m["v"] = t + outer\n'
            '    ] else: [\n'
            '        letx t: i + 7\n'
            '        letx u: t * 2\n'
            '        m["v"] = u + outer\n'
            '    ]\n'
            '    i = i + 1\n'
            ']\n'
            'write(map.get(m, "v"))\n'
            'write(outer)\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["112\n", "100\n"],
        desc="Finding 6: letx locals inside both if branches compile and stay scoped",
    ),
    dict(
        name="p4_branch_letx_shadow_declines",
        src=(
            'letx x: 5\n'
            'letx m: #{}\n'
            'letx i: 0\n'
            'cycle while i <| 4: [\n'
            '    letx x: i * 10\n'
            '    if i % 2 == 0: [\n'
            '        letx x: i + 1\n'
            '        m["v"] = x\n'
            '    ] else: [\n'
            '        letx y: x + 2\n'
            '        m["v"] = y\n'
            '    ]\n'
            '    m["o"] = x\n'
            '    i = i + 1\n'
            ']\n'
            'write(map.get(m, "v"))\n'
            'write(map.get(m, "o"))\n'
            'write(x)\n'
        ),
        min_native=0, min_compiled=0, expect_rc=0,
        must_stdout=["32\n", "30\n", "5\n"],
        desc="Finding 6: shadowed loop/branch letx bodies stay VM parity-safe",
    ),
    dict(
        name="p4_branch_alias_declines_parity",
        src=(
            'letx s: "ab"\n'
            'letx m: #{}\n'
            'letx i: 0\n'
            'cycle while i <| 3: [\n'
            '    if 0 <| i: [\n'
            '        letx t: str.upper(s)\n'
            '        m["v"] = t\n'
            '    ] else: [\n'
            '        letx u: i + 1\n'
            '        m["v"] = u\n'
            '    ]\n'
            '    i = i + 1\n'
            ']\n'
            'write(map.get(m, "v"))\n'
        ),
        min_native=0, min_compiled=0, expect_rc=0,
        must_stdout=["AB\n"],
        desc="Finding 6: function aliases inside branches decline identically",
    ),
    dict(
        name="p4_func_arith_native",
        src=(
            'func calc(a, b) -> int: [\n'
            '    letx m: #{ "x": a }\n'
            '    letx y: m["x"] * b + (a - b)\n'
            '    <~ y / 2\n'
            ']\n'
            'func fcalc(a, b) -> float: [\n'
            '    letx m: #{ "x": a }\n'
            '    letx y: m["x"] * 1.5 + b\n'
            '    <~ -y / 2.0\n'
            ']\n'
            'write(calc(7, 3))\n'
            'write(calc(-9, 4))\n'
            'write(fcalc(3, 2))\n'
            'write(fcalc(3.5, 2))\n'
        ),
        min_native=4, min_compiled=3, expect_rc=0,
        must_stdout=["12\n", "-24\n", "-3.25\n", "-3.625\n"],
        desc="Finding 4: function-body native int/float arithmetic matches VM",
    ),

    # ── Polish 5: selective builtins `str.replace`, `list.slice` ──────────
    dict(
        name="p5_replace_native",
        src=(
            'letx m: #{}\n'
            'letx s: "banana"\n'
            'letx i: 0\n'
            'cycle while i <| 3: [\n'
            '    letx r: str.replace(s, "an", "AN")\n'
            '    s = str.replace(r, "a", "x")\n'
            '    m["r"] = r\n'
            '    m["s"] = s\n'
            '    i = i + 1\n'
            ']\n'
            'write(map.get(m, "r"))\n'
            'write(map.get(m, "s"))\n'
            'write(str.replace("aaa", "", "z"))\n'
            'write(str.replace("hello", "l", ""))\n'
            'write(str.replace("héllo héllo", "é", "e"))\n'
            'write(str.replace("abc", "z", "y"))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["bANANx\n", "bANANx\n", "aaa\n", "heo\n",
                     "hello hello\n", "abc\n"],
        desc="Finding 7: native str.replace (multiple, empty old, UTF-8, no match)",
    ),
    dict(
        name="p5_replace_in_func_native",
        src=(
            'func rep(s, old, nw) -> str: [\n'
            '    <~ str.replace(s, old, nw)\n'
            ']\n'
            'letx m: #{}\n'
            'letx i: 0\n'
            'letx s: "a-b-a"\n'
            'cycle while i <| 2: [\n'
            '    s = rep(s, "a", "xy")\n'
            '    m["s"] = s\n'
            '    i = i + 1\n'
            ']\n'
            'write(s)\n'
            'write(rep("aaaa", "aa", "b"))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["xy-b-xy\n", "bb\n"],
        desc="Finding 7: str.replace inside an inlined leaf function runs native",
    ),
    dict(
        name="p5_slice_native",
        src=(
            'letx xs: /["a", "b", "c", "d"]\n'
            'letx m: #{}\n'
            'letx i: 0\n'
            'letx total: 0\n'
            'cycle while i <| 3: [\n'
            '    letx ys: list.slice(xs, 1, 3)\n'
            '    m["v"] = ys[0]\n'
            '    total = total + list.len(list.slice(xs, 0, i + 1))\n'
            '    i = i + 1\n'
            ']\n'
            'write(m["v"])\n'
            'write(total)\n'
            'letx ns: /[10, 20, 30, 40]\n'
            'write(list.len(list.slice(ns, -3, -1)))\n'
            'write(list.slice(ns, 2, 99)[1])\n'
            'write(list.slice(ns, 1, 3)[-1])\n'
            'write(list.len(list.slice(ns, 5, 2)))\n'
            'write(list.len(list.slice(ns, 2, 2)))\n'
            'write(list.len(list.slice(list.slice(ns, 1, 4), 1, 2)))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["b\n", "6\n", "2\n", "40\n", "30\n", "0\n",
                     "0\n", "1\n"],
        desc="Finding 7: native list.slice (negatives, clamp, empty, chained, index)",
    ),
    dict(
        name="p5_slice_float_empty_native",
        src=(
            'letx fs: /[1.5, 2.5, 3.5]\n'
            'letx es: /[]\n'
            'letx m: #{}\n'
            'letx i: 0\n'
            'letx acc: 0\n'
            'cycle while i <| 2: [\n'
            '    letx f: list.slice(fs, 1, 3)[0]\n'
            '    m["f"] = f\n'
            '    acc = acc + list.len(list.slice(es, 0, 5))\n'
            '    i = i + 1\n'
            ']\n'
            'write(map.get(m, "f"))\n'
            'write(acc)\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["2.5\n", "0\n"],
        desc="Finding 7: list.slice keeps float element type and accepts an untyped list",
    ),
    dict(
        name="p5_err_replace_types",
        src=(
            'letx m: #{}\n'
            'letx i: 0\n'
            'cycle while i <| 1: [\n'
            '    m["v"] = str.replace("abc", 1, "x")\n'
            '    i = i + 1\n'
            ']\n'
        ),
        min_native=0, min_compiled=0, expect_rc=1, expect_declined=1,
        must_stderr=["str.replace() requires three strings", "runtime:4:14"],
        desc="Finding 7: non-string str.replace arg declines so VM raises exact error",
    ),
    dict(
        name="p5_err_slice_not_list",
        src=(
            'letx m: #{}\n'
            'letx i: 0\n'
            'cycle while i <| 1: [\n'
            '    m["v"] = list.slice("nope", 0, 1)\n'
            '    i = i + 1\n'
            ']\n'
        ),
        min_native=0, min_compiled=0, expect_rc=1, expect_declined=1,
        must_stderr=["list.slice() requires a list", "runtime:4:14"],
        desc="Finding 7: list.slice on a non-list declines to the VM's exact error",
    ),
    dict(
        name="p5_err_slice_bad_indices",
        src=(
            'letx xs: /[1, 2]\n'
            'letx m: #{}\n'
            'letx i: 0\n'
            'cycle while i <| 1: [\n'
            '    m["v"] = list.slice(xs, 0, "1")\n'
            '    i = i + 1\n'
            ']\n'
        ),
        min_native=0, min_compiled=0, expect_rc=1, expect_declined=1,
        must_stderr=["list.slice() requires integer indices", "runtime:5:14"],
        desc="Finding 7: non-integer list.slice index declines to the VM's exact error",
    ),
    dict(
        name="p5_slice_block_native",
        src=(
            'letx s: "alpha"\n'
            'letx xs: /[1, 2, 3, 4]\n'
            'letx m: #{}\n'
            'letx i: 0\n'
            'if list.len(xs) == 4: [\n'
            '    s = str.replace(s, "a", "A")\n'
            '    xs = list.slice(xs, 1, 3)\n'
            '    m["n"] = list.len(xs)\n'
            '    i = i + 1\n'
            ']\n'
            'write(s)\n'
            'write(list.len(xs))\n'
            'write(map.get(m, "n"))\n'
            'write(i)\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["AlphA\n", "2\n", "2\n", "1\n"],
        desc="Finding 7: str.replace and list.slice run native inside a block site",
    ),
    # ── Phase 4 (P4-3): `str.bytes`, `str.char` ───────────────────────────
    dict(
        name="p4_str_bytes_native",
        src=(
            'letx m: #{}\n'
            'letx s: "héllo"\n'
            'letx i: 0\n'
            'letx acc: 0\n'
            'cycle while i <| 3: [\n'
            '    acc = acc + str.bytes(s)\n'
            '    m["b"] = str.bytes("abc")\n'
            '    m["k"] = str.bytes("héllo")\n'
            '    i = i + 1\n'
            ']\n'
            'write(acc)\n'
            'write(map.get(m, "b"))\n'
            'write(map.get(m, "k"))\n'
            'write(str.bytes(s))\n'
            'write(str.bytes(""))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["18\n", "3\n", "6\n", "6\n", "0\n"],
        desc="P4: native str.bytes counts bytes (UTF-8, const fold, empty)",
    ),
    dict(
        name="p4_str_char_utf8_native",
        src=(
            'letx m: #{}\n'
            'letx s: "héllo"\n'
            'letx n: 0\n'
            'letx i: 0\n'
            'cycle while i <| 5: [\n'
            '    m["c"] = str.char(s, i)\n'
            '    n = n + str.bytes(m["c"])\n'
            '    i = i + 1\n'
            ']\n'
            'write(map.get(m, "c"))\n'
            'write(n)\n'
            'write(str.char(s, -1))\n'
            'write(str.char(s, 1))\n'
            'write(str.char("abc", -3))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["o\n", "6\n", "o\n", "é\n", "a\n"],
        desc="P4: native str.char walks UTF-8 code points, negative counts from end",
    ),
    dict(
        name="p4_str_char_in_func_native",
        src=(
            'func pick(s: str, i: int) -> str: [\n'
            '    <~ str.char(s, i)\n'
            ']\n'
            'func blen(s: str) -> int: [\n'
            '    <~ str.bytes(s)\n'
            ']\n'
            'letx m: #{}\n'
            'letx i: 0\n'
            'cycle while i <| 2: [\n'
            '    m["c"] = pick("héllo", 1)\n'
            '    m["n"] = blen("héllo")\n'
            '    i = i + 1\n'
            ']\n'
            'write(map.get(m, "c"))\n'
            'write(map.get(m, "n"))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["é\n", "6\n"],
        desc="P4: str.char and str.bytes run native inside inlined leaf functions",
    ),
    dict(
        name="p4_err_char_range",
        src=(
            'letx m: #{}\n'
            'letx s: "héllo"\n'
            'letx i: 0\n'
            'cycle while i <| 1: [\n'
            '    m["c"] = str.char(s, 5)\n'
            '    i = i + 1\n'
            ']\n'
        ),
        # the call errors inside native code on its first entry, so the
        # stats count it under errors (not native) while compiled=1 proves
        # the site was specialized rather than declined to the VM.
        min_native=0, min_compiled=1, expect_rc=1,
        must_stderr=["str.char() index out of range", "runtime:5:14"],
        desc="P4: native str.char range error matches the VM message and position",
    ),
    dict(
        name="p4_err_bytes_not_str",
        src=(
            'letx m: #{}\n'
            'letx i: 0\n'
            'cycle while i <| 1: [\n'
            '    m["b"] = str.bytes(5)\n'
            '    i = i + 1\n'
            ']\n'
        ),
        min_native=0, min_compiled=0, expect_rc=1, expect_declined=1,
        must_stderr=["str.bytes() requires a string", "runtime:4:14"],
        desc="P4: non-string str.bytes declines so the VM raises its exact error",
    ),
    dict(
        name="p4_err_char_bad_index",
        src=(
            'letx m: #{}\n'
            'letx i: 0\n'
            'cycle while i <| 1: [\n'
            '    m["c"] = str.char("abc", "1")\n'
            '    i = i + 1\n'
            ']\n'
        ),
        min_native=0, min_compiled=0, expect_rc=1, expect_declined=1,
        must_stderr=["str.char() index must be an integer", "runtime:4:14"],
        desc="P4: non-integer str.char index declines to the VM's exact error",
    ),
    # ── Phase 4 (P4-4): `list.merge`, `map.merge` ─────────────────────────
    dict(
        name="p4_list_merge_native",
        src=(
            'letx m: #{}\n'
            'letx a: /[1, 2]\n'
            'letx b: /[3, 4]\n'
            'letx i: 0\n'
            'letx acc: 0\n'
            'cycle while i <| 3: [\n'
            '    letx c: list.merge(a, b)\n'
            '    acc = acc + c[0]\n'
            '    acc = acc + c[3]\n'
            '    m["n"] = list.len(c)\n'
            '    m["a"] = a[0]\n'
            '    m["b"] = b[1]\n'
            '    list.push(c, 9)\n'
            '    m["n2"] = list.len(c)\n'
            '    m["an"] = list.len(a)\n'
            '    i = i + 1\n'
            ']\n'
            'write(acc)\n'
            'write(map.get(m, "n"))\n'
            'write(map.get(m, "a"))\n'
            'write(map.get(m, "b"))\n'
            'write(map.get(m, "n2"))\n'
            'write(map.get(m, "an"))\n'
            'write(list.merge(/[], /[]))\n'
            'write(list.merge(/[1], /[2, 3]))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["15\n", "4\n", "1\n", "4\n", "5\n", "2\n", "[]\n",
                     "[1, 2, 3]\n"],
        desc="P4: native list.merge keeps a-then-b order, clones items, source lists untouched",
    ),
    dict(
        name="p4_map_merge_native",
        src=(
            'letx mi: #{"v": 0}\n'
            'letx mm: #{"s": ""}\n'
            'letx ma: #{"x": 1, "y": 2}\n'
            'letx mb: #{"y": 20, "z": 3}\n'
            'letx i: 0\n'
            'cycle while i <| 3: [\n'
            '    letx c2: map.merge(ma, mb)\n'
            '    letx ks: map.keys(c2)\n'
            '    mi["k"] = map.get(c2, "y")\n'
            '    mi["vx"] = map.get(c2, "x")\n'
            '    mi["vz"] = map.get(c2, "z")\n'
            '    mi["n"] = list.len(ks)\n'
            '    mm["k0"] = ks[0]\n'
            '    mm["k1"] = ks[1]\n'
            '    mm["k2"] = ks[2]\n'
            '    map.del(c2, "z")\n'
            '    mi["m"] = list.len(map.keys(c2))\n'
            '    i = i + 1\n'
            ']\n'
            'write(map.get(mi, "k"))\n'
            'write(map.get(mi, "vx"))\n'
            'write(map.get(mi, "vz"))\n'
            'write(map.get(mi, "n"))\n'
            'write(map.get(mm, "k0"))\n'
            'write(map.get(mm, "k1"))\n'
            'write(map.get(mm, "k2"))\n'
            'write(map.get(mi, "m"))\n'
            'write(map.get(ma, "y"))\n'
            'write(map.get(mb, "z"))\n'
            'write(map.merge(#{"a": 1}, #{"b": 2}))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["20\n", "1\n", "3\n", "3\n", "x\n", "y\n", "z\n", "2\n",
                     "2\n", "3\n", "#{\"a\": 1, \"b\": 2}\n"],
        desc="P4: native map.merge, b wins on conflicts and moves the key last; inputs untouched",
    ),
    dict(
        name="p4_list_merge_temp_operand",
        src=(
            'letx m: #{}\n'
            'letx a: /[1, 2, 3]\n'
            'letx b: /[4]\n'
            'letx i: 0\n'
            'letx acc: 0\n'
            'cycle while i <| 2: [\n'
            '    letx c: list.merge(list.slice(a, 0, 2), b)\n'
            '    acc = acc + c[2]\n'
            '    m["n"] = list.len(c)\n'
            '    i = i + 1\n'
            ']\n'
            'write(acc)\n'
            'write(map.get(m, "n"))\n'
        ),
        min_native=1, min_compiled=1, expect_rc=0,
        must_stdout=["8\n", "3\n"],
        desc="P4: list.merge accepts a temporary list.slice result as its first operand",
    ),
    dict(
        name="p4_err_list_merge_not_list",
        src=(
            'letx m: #{}\n'
            'letx i: 0\n'
            'cycle while i <| 1: [\n'
            '    m["v"] = list.merge(1, /[1])\n'
            '    i = i + 1\n'
            ']\n'
        ),
        min_native=0, min_compiled=0, expect_rc=1, expect_declined=1,
        must_stderr=["list.merge() requires two lists", "runtime:4:14"],
        desc="P4: non-list list.merge argument declines so the VM raises its exact error",
    ),
    dict(
        name="p4_err_map_merge_not_map",
        src=(
            'letx m: #{}\n'
            'letx i: 0\n'
            'cycle while i <| 1: [\n'
            '    m["v"] = map.merge(1, #{"a": 1})\n'
            '    i = i + 1\n'
            ']\n'
        ),
        min_native=0, min_compiled=0, expect_rc=1, expect_declined=1,
        must_stderr=["map.merge() requires (map, map)", "runtime:4:14"],
        desc="P4: non-map map.merge argument declines so the VM raises its exact error",
    ),
    dict(
        name="p4_merge_mixed_elements_decline",
        src=(
            'letx m: #{}\n'
            'letx a: /[1]\n'
            'letx b: #{"k": "s"}\n'
            'letx i: 0\n'
            'cycle while i <| 2: [\n'
            '    letx c: list.merge(a, /["x"])\n'
            '    m["n"] = list.len(c)\n'
            '    letx d: map.merge(b, #{"k": 5})\n'
            '    m["k"] = map.get(d, "k")\n'
            '    i = i + 1\n'
            ']\n'
            'write(map.get(m, "n"))\n'
            'write(map.get(m, "k"))\n'
            'write(list.merge(a, /["x"]))\n'
        ),
        min_native=0, min_compiled=0, expect_rc=0, expect_declined=1,
        must_stdout=["2\n", "5\n", "[1, \"x\"]\n"],
        desc="P4: different element types decline to the VM (mixed lists/maps stay on VM)",
    ),
]



def main():
    if len(sys.argv) < 3:
        print("usage: sjit_call_corpus.py <bloomx> <vmonly> [name-filter]")
        return 2
    binary, vmonly = sys.argv[1], sys.argv[2]
    flt = sys.argv[3] if len(sys.argv) > 3 else None
    bad = 0
    names = set()
    ran = 0
    for sc in SCENARIOS:
        if sc["name"] in names:
            print("FAIL: duplicate scenario name %s" % sc["name"])
            bad += 1
            continue
        names.add(sc["name"])
        if flt and flt not in sc["name"]:
            continue
        ran += 1
        ok, detail, st = run_scenario(binary, vmonly, sc)
        if ok and st is not None:
            if "min_deopt" in sc and st["deopt"] < sc["min_deopt"]:
                ok = False
                detail = "deopt=%d < required %d" % (st["deopt"], sc["min_deopt"])
            if "expect_declined" in sc and st["declined"] != sc["expect_declined"]:
                ok = False
                detail = "declined=%d expected %d" % (st["declined"], sc["expect_declined"])
        if not ok:
            bad += 1
            print("FAIL [call] %s\n%s" % (sc["name"], detail))
        else:
            print("PASS [call] %-46s native=%d compiled=%d deopt=%d declined=%d  (%s)" %
                  (sc["name"], st["native"], st["compiled"], st["deopt"],
                   st["declined"], sc.get("desc", "")))
    print("sjit_call_corpus: %d scenarios, %d failures, 3-way byte-identical required" %
          (ran, bad))
    return 1 if bad or ran == 0 else 0


if __name__ == "__main__":
    sys.exit(main())
