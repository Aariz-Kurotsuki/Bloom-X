#!/usr/bin/env python3
"""
gen.py — generate a "diverse instructions" program for the JIT.

The point is the opposite of benchmarks/jit_loops: instead of one hot loop
executed millions of times, the program contains many *different* loops and
expressions, each executed only a few times (default 3 iterations).  Every
compiled instruction therefore runs no more than a few times, so the run is
dominated by per-site setup (site build, x64 codegen, code-buffer mmap) and
by the diversity of the instruction sequences, not by hot-loop throughput.

Each loop / expression is a small function inside its own `if true: [ ... ]`
scope (so every site gets a fresh bytecode chunk: the compiler's constant,
name and 255-runner limits are per chunk), then called once and folded into
one integer checksum.

With --mixed, each loop exercises a different loop-body feature added by
the loop-body batch: list indexing, loop-body `letx` locals, numeric
builtins, inlined pure user calls, `cycle N`, `switch` and `cycle each`
(plus the same independent expression sites).

Usage:
    python3 gen.py [--loops 240] [--exprs 120] [--iters 3] [--seed 7] > out.bx
    python3 gen.py --mixed [--groups 12] [--exprs 60] [--seed 7] > out.bx
"""
import argparse
import random
import sys

INT_LITS = [1, 2, 3, 4, 5, 6, 7, 8, 9]
FLT_LITS = ["0.25", "0.5", "0.75", "0.125", "0.0625", "1.0", "1.5", "2.5",
            "-2.5"]
INT_OPS = ["+", "-", "*"]
CMP_OPS = ["<|", "|>", "<=", ">=", "==", "!="]


def gen(loops, exprs, iters, seed):
    rng = random.Random(seed)
    items = []          # each item: list of lines for one func f() -> int

    for k in range(loops):
        a0 = INT_LITS[k % len(INT_LITS)]
        b0 = INT_LITS[(k * 3 + 1) % len(INT_LITS)]
        d = INT_LITS[(k * 2 + 1) % len(INT_LITS)]
        c1 = INT_LITS[(k * 5) % len(INT_LITS)]
        c2 = INT_LITS[(k * 7 + 2) % len(INT_LITS)]
        fl1 = FLT_LITS[k % len(FLT_LITS)]
        fl2 = FLT_LITS[(k * 3) % len(FLT_LITS)]
        o1 = INT_OPS[k % 3]
        o2 = INT_OPS[(k // 3 + 1) % 3]
        cmp1 = CMP_OPS[k % 6]
        cmp2 = CMP_OPS[(k * 5 + 1) % 6]

        b = [f"// loop {k}: distinct body, {iters} iterations"]
        b.append(f"letx a: {a0}")
        b.append(f"letx b: {b0}")
        b.append("letx i: 0")
        b.append("letx f: 0.0")
        b.append(f"cycle while i <| {iters}: [")
        # 1) arithmetic chain with a per-loop operator/constant mix
        if k % 4 == 0:
            s1 = f"a = a + (i + {d}) % (b + {c1})"
        elif k % 4 == 1:
            s1 = f"a = (a {o1} {c1}) {o2} (i + {d})"
        elif k % 4 == 2:
            s1 = f"b = (b {o1} i) {o2} {c2} - a"
        else:
            s1 = f"a = a {o1} (b {o2} {c2}) - i"
        b.append("    " + s1)
        # 2) branch on a comparison, varying operator and sides
        if k % 3 == 0:
            b.append(f"    if a {cmp1} (b + {c1}): [")
            b.append("        b = b + i")
            b.append("    ] else: [")
            b.append(f"        b = b - {d}")
            b.append("    ]")
        elif k % 3 == 1:
            b.append(f"    if (i * {d} + a) {cmp2} b: [")
            b.append("        a = a - 1")
            b.append("    ]")
        # 3) float mix / nested if for some loops
        if k % 5 == 0:
            b.append(f"    f = f + float(a) * {fl1} - float(i) * {fl2}")
            b.append(f"    if f |> {fl1}: [ f = f - 1.0 ] elif f <| -2.5: [ f = f + 0.5 ]")
        elif k % 5 == 1:
            b.append("    if i == 1: [")
            b.append("        if b != a: [ b = b + 3 ]")
            b.append("    ]")
        # 4) accumulate so the output is one checksum
        b.append("    acc = acc + a * 2 + b - i")
        if k % 6 == 0:
            b.append("    f = f + float((i + 1) % 7) * 0.125")
        b.append("    i = i + 1")
        b.append("]")
        b.append("<~ acc + int(f * 8.0)")
        items.append(b)

    # Independent expression sites: each function's `letx e: ...` RHS (or
    # the if condition) is its own JIT site and is evaluated exactly once.
    for k in range(exprs):
        o1 = INT_OPS[k % 3]
        o2 = INT_OPS[(k // 3 + 1) % 3]
        c1 = INT_LITS[(k * 4) % len(INT_LITS)]
        c2 = INT_LITS[(k * 7 + 3) % len(INT_LITS)]
        fl1 = FLT_LITS[(k * 2) % len(FLT_LITS)]
        cmp1 = CMP_OPS[(k * 3) % 6]
        b = [f"// expression {k}"]
        b.append(f"letx a: {c1}")
        b.append(f"letx b: {c2}")
        if k % 3 == 0:
            e = f"((a + {c1}) {o1} ({c2} - b)) {o2} {c1}"
            b.append(f"letx e: {e}")
            b.append("<~ e")
        elif k % 3 == 1:
            e = f"(float(a) + {fl1}) {o1} (float(b) - {fl1})"
            b.append(f"letx e: {e}")
            b.append("<~ int(e)")
        else:
            e = f"((a {o1} b) {o2} {c1}) % {c2 + 1}"
            b.append(f"letx e: {e}")
            b.append(f"if e {cmp1} {c1}: [")
            b.append("    <~ e + 1")
            b.append("] else: [")
            b.append("    <~ e - 1")
            b.append("]")
        items.append(b)

    # Bytecode limits are per chunk: constants, names and JIT runners are
    # 8-bit indexed.  A function definition itself is one constant in the
    # enclosing chunk, so group items into helper functions of at most
    # GROUP nested function definitions each.
    GROUP = 16
    out = ["// generated by benchmarks/jit_diverse/gen.py — do not edit by hand",
           "letx acc: 0", ""]
    for g in range(0, len(items), GROUP):
        chunk = items[g:g + GROUP]
        out.append(f"// group {g // GROUP}: {len(chunk)} sites")
        out.append("if true: [")
        out.append(f"    func g{g // GROUP}() -> int: [")
        out.append("        letx acc: 0")
        for b in chunk:
            out.append("        if true: [")
            out.append("            func f() -> int: [")
            for line in b:
                out.append("                " + line)
            out.append("            ]")
            out.append("            acc = acc + f()")
            out.append("        ]")
        out.append("        <~ acc")
        out.append("    ]")
        out.append(f"    acc = acc + g{g // GROUP}()")
        out.append("]")
        out.append("")
    out.append("write(str(acc))")
    return "\n".join(out) + "\n"


MIXED_HELPERS = [
    "func h_add(x: int, y: int) -> int: [ <~ x + y * 2 ]",
    "func h_mix(x: int, y: int) -> int: [",
    "    if x |> y: [ <~ x - y ]",
    "    <~ y - x + 1",
    "]",
    "func h_fsq(x: float) -> float: [ <~ x * x ]",
    "",
]


def gen_mixed(groups, exprs, seed):
    """Mixed loop-body workload: `groups` groups of 16 functions plus
    `exprs` independent expression functions."""
    del seed  # deterministic content; kept for CLI symmetry with gen()
    items = []
    for k in range(groups * 16):
        c1 = 1 + (k * 3) % 7
        c2 = 2 + (k * 5) % 6
        c3 = 1 + (k * 7) % 5
        b = ["// mixed item %d" % k]
        kind = k % 6
        if kind == 0:
            b += [
                "letx xs: /[3, 1, 4, 1, 5, 9, 2, 6]",
                "letx i: 0",
                "letx s: 0",
                "letx f: 0.0",
                "cycle while i <| 6: [",
                "    letx v: xs[(i * 3) % 8]",
                "    s = s + v * 3 - i",
                "    f = f + float(v) * 0.25",
                "    i = i + 1",
                "]",
                "<~ s + int(f * 4.0)",
            ]
        elif kind == 1:
            b += [
                "letx i: 0",
                "letx a: %d" % (c1 + 5),
                "letx b: 0",
                "letx f: 1.0",
                "cycle while i <| 5: [",
                "    a = abs(a - i * 2)",
                "    b = b + floor(float(a) * 0.75) + ceil(float(i) * 0.5)",
                "    f = f + sqrt(float(a + 1))",
                "    i = i + 1",
                "]",
                "<~ a + b + int(f * 2.0)",
            ]
        elif kind == 2:
            b += [
                "letx i: 0",
                "letx s: 0",
                "letx f: 0.0",
                "cycle while i <| 6: [",
                "    s = s + h_add(i, %d) + h_mix(i * 2, %d)" % (c1, c2),
                "    f = f + h_fsq(float(i) * 0.5)",
                "    i = i + 1",
                "]",
                "<~ s + int(f * 2.0)",
            ]
        elif kind == 3:
            b += [
                "letx s: 0",
                "letx x: %d" % (c1 + 2),
                "cycle 5: [",
                "    switch x % 3: [",
                "        case 0: [ s = s + x ]",
                "        case 1: [ s = s - 1 ]",
                "        else: [ s = s + 2 ]",
                "    ]",
                "    x = x + 1",
                "]",
                "<~ s",
            ]
        elif kind == 4:
            b += [
                "letx xs: /[2, -3, 5, -7, 11]",
                "letx s: 0",
                "letx f: 0.0",
                "cycle each x in xs: [",
                "    s = s + abs(x) * %d" % c3,
                "    f = f + float(x) * 0.5",
                "]",
                "<~ s + int(f * 8.0)",
            ]
        else:
            b += [
                "letx i: 0",
                "letx a: %d" % c1,
                "letx b: %d" % c2,
                "letx f: 0.0",
                "cycle while i <| 4: [",
                "    letx d: a - b",
                "    if d |> 0: [ a = a + i ]",
                "    elif d <| 0: [ b = b + 1 ]",
                "    else: [ a = b ]",
                "    f = f + float(a) * 0.5 - float(d) * 0.125",
                "    i = i + 1",
                "]",
                "<~ a + b + int(f * 8.0)",
            ]
        items.append(b)

    for k in range(exprs):
        c1 = 1 + (k * 4) % 9
        c2 = 2 + (k * 7 + 3) % 9
        c3 = 1 + (k * 2) % 5
        b = ["// mixed expr %d" % k]
        b += ["letx a: %d" % c1, "letx b: %d" % c2, "letx f: 0.25"]
        if k % 3 == 0:
            b += ["letx e: ((a + %d) * (b - %d)) - %d" % (c1, c2, c3), "<~ e"]
        elif k % 3 == 1:
            b += ["letx e: (float(a) + 0.5) * (float(b) - 0.25) + f",
                  "<~ int(e * 4.0)"]
        else:
            b += ["letx e: ((a * b) + %d) %% %d" % (c3, c2 + 1),
                  "if e <| %d: [ <~ e + %d ] else: [ <~ e - %d ]" % (c1, c3, c3)]
        items.append(b)

    GROUP = 16
    out = ["// generated by benchmarks/jit_diverse/gen.py --mixed — do not edit by hand",
           "letx acc: 0", ""]
    out += MIXED_HELPERS
    for g in range(0, len(items), GROUP):
        chunk = items[g:g + GROUP]
        out.append("// group %d: %d sites" % (g // GROUP, len(chunk)))
        out.append("if true: [")
        out.append("    func g%d() -> int: [" % (g // GROUP))
        out.append("        letx acc: 0")
        for b in chunk:
            out.append("        if true: [")
            out.append("            func f() -> int: [")
            for line in b:
                out.append("                " + line)
            out.append("            ]")
            out.append("            acc = acc + f()")
            out.append("        ]")
        out.append("        <~ acc")
        out.append("    ]")
        out.append("    acc = acc + g%d()" % (g // GROUP))
        out.append("]")
        out.append("")
    out.append("write(str(acc))")
    return "\n".join(out) + "\n"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--loops", type=int, default=240)
    ap.add_argument("--exprs", type=int, default=120)
    ap.add_argument("--iters", type=int, default=3)
    ap.add_argument("--seed", type=int, default=7)
    ap.add_argument("--mixed", action="store_true",
                    help="generate the mixed loop-body feature workload")
    ap.add_argument("--groups", type=int, default=12,
                    help="with --mixed: groups of 16 functions (default 12 = 192 loops)")
    a = ap.parse_args()
    if a.mixed:
        sys.stdout.write(gen_mixed(a.groups, a.exprs, a.seed))
    else:
        sys.stdout.write(gen(a.loops, a.exprs, a.iters, a.seed))


if __name__ == "__main__":
    main()
