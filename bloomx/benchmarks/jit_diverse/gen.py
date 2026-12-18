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

Usage:
    python3 gen.py [--loops 240] [--exprs 120] [--iters 3] [--seed 7] > out.bx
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


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--loops", type=int, default=240)
    ap.add_argument("--exprs", type=int, default=120)
    ap.add_argument("--iters", type=int, default=3)
    ap.add_argument("--seed", type=int, default=7)
    a = ap.parse_args()
    sys.stdout.write(gen(a.loops, a.exprs, a.iters, a.seed))


if __name__ == "__main__":
    main()
