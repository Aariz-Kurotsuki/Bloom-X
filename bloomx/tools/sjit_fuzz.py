#!/usr/bin/env python3
"""sjit_fuzz.py — differential fuzzer over string functions.

Generates random functions built from the Stage 1 corpus (string literals,
int/float/bool literals, concat, comparisons, len, str.from, str.upper/
lower/trim, starts_with/ends_with/has/index, repeat with small counts,
split/join, if/elif/else, not, letx, assignment) and random calls, some
with values that trigger VM errors.  Every program must have byte-identical
stdout, stderr (stats stripped) and exit status between VM-only and
JIT+SJIT.

Usage: tools/sjit_fuzz.py <bloomx> <vmonly> [count] [seed]
"""
import os
import random
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from sjit_harness import run_program

STRS = ['""', '"a"', '"ab"', '"abc"', '"Hello"', '"  pad  "', '"héllo"',
        '"a,b,,c"', '"x:y"', '"MiXeD"', '"line\\nbreak"', '"tab\\there"',
        '"q\\"q"', '"\\u00e9"', '"zzz"', '"one two"']
INTS = ["0", "1", "-1", "2", "3", "5", "10"]
FLOATS = ["0.5", "-1.25", "2.0", "3.14159"]
BOOLS = ["true", "false"]


def gen_expr(rng, depth, vars_by_type):
    """Generate an expression of a random supported type, or None."""
    if depth <= 0 or rng.random() < 0.35:
        t = rng.choice(["str", "str", "int", "float", "bool"])
        cands = vars_by_type.get(t, [])
        if cands and rng.random() < 0.7:
            return t, rng.choice(cands)
        if t == "str":
            return "str", rng.choice(STRS)
        if t == "int":
            return "int", rng.choice(INTS)
        if t == "float":
            return "float", rng.choice(FLOATS)
        return "bool", rng.choice(BOOLS)
    kind = rng.randrange(12)
    if kind in (0, 1):  # concat
        t1, e1 = gen_expr(rng, depth - 1, vars_by_type)
        t2, e2 = gen_expr(rng, depth - 1, vars_by_type)
        if t1 == "str" and t2 == "str":
            return "str", "(%s + %s)" % (e1, e2)
        return "str", rng.choice(STRS)
    if kind == 2:  # str ops on one string
        fn = rng.choice(["str.upper", "str.lower", "str.trim", "str.from"])
        t, e = gen_expr(rng, depth - 1, vars_by_type)
        if fn == "str.from":
            return "str", "str.from(%s)" % e
        if t == "str":
            return "str", "%s(%s)" % (fn, e)
        return "str", "%s(%s)" % (fn, rng.choice(STRS))
    if kind == 3:  # str.len
        t, e = gen_expr(rng, depth - 1, vars_by_type)
        if t == "str":
            return "int", "str.len(%s)" % e
        return "int", rng.choice(INTS)
    if kind == 4:  # binary string predicate
        fn = rng.choice(["str.starts_with", "str.ends_with", "str.has",
                         "str.index", "str.split", "str.repeat"])
        t1, e1 = gen_expr(rng, depth - 1, vars_by_type)
        if t1 != "str":
            e1 = rng.choice(STRS)
        if fn == "str.repeat":
            t2, e2 = gen_expr(rng, depth - 1, vars_by_type)
            if t2 != "int":
                e2 = str(rng.randint(-1, 3))
            return "str", "str.repeat(%s, %s)" % (e1, e2)
        if fn == "str.split":
            t2, e2 = gen_expr(rng, depth - 1, vars_by_type)
            if t2 != "str":
                e2 = rng.choice(['","', '":"', '""', '" "', '"o"'])
            return "str", 'str.join(str.split(%s, %s), "|")' % (e1, e2)
        t2, e2 = gen_expr(rng, depth - 1, vars_by_type)
        if t2 != "str":
            e2 = rng.choice(['"a"', '"l"', '""', '","', '"zz"'])
        if fn == "str.index":
            return "int", "str.index(%s, %s)" % (e1, e2)
        return "bool", "%s(%s, %s)" % (fn, e1, e2)
    if kind in (5, 6):  # comparison
        t1, e1 = gen_expr(rng, depth - 1, vars_by_type)
        t2, e2 = gen_expr(rng, depth - 1, vars_by_type)
        if t1 != t2:
            op = rng.choice(["==", "!="])
        else:
            op = rng.choice(["==", "!=", "<|", "|>", "<=", ">="])
        if t1 == t2 and t1 in ("str", "int"):
            return "bool", "(%s %s %s)" % (e1, op, e2)
        if t1 == "bool" and t2 == "bool":
            return "bool", "(%s %s %s)" % (e1, rng.choice(["==", "!="]), e2)
        return "bool", rng.choice(BOOLS)
    if kind == 7:  # not
        t, e = gen_expr(rng, depth - 1, vars_by_type)
        if t == "bool":
            return "bool", "not (%s)" % e
        return "bool", "not (%s == %s)" % (e, e)
    if kind == 8:  # length comparison with int
        t, e = gen_expr(rng, depth - 1, vars_by_type)
        if t != "str":
            e = rng.choice(STRS)
        op = rng.choice(["<|", "|>", "<=", ">=", "==", "!="])
        return "bool", "(str.len(%s) %s %d)" % (e, op, rng.randint(0, 5))
    return "bool", rng.choice(BOOLS)


def gen_program(rng, fi):
    nparams = rng.randint(1, 3)
    ptypes = [rng.choice(["str", "str", "str", "int", "float", "bool"])
              for _ in range(nparams)]
    params = ["p%d" % i for i in range(nparams)]
    vars_by_type = {"str": [], "int": [], "float": [], "bool": []}
    for p, t in zip(params, ptypes):
        vars_by_type[t].append(p)
    lines = []
    source_expr = None
    if rng.random() < 0.6:
        local_t = rng.choice(["str", "str", "bool", "int"])
        t, e = gen_expr(rng, 2, vars_by_type)
        if t != local_t:
            if t == "str":
                e = rng.choice(STRS)
            elif t == "int":
                e = rng.choice(INTS)
            else:
                e = rng.choice(BOOLS)
        lines.append("    letx loc: %s" % e)
        vars_by_type[local_t].append("loc")
    if rng.random() < 0.5:
        # conditional update of a string local
        if "loc" in vars_by_type["str"]:
            cond = []
            for _ in range(3):
                t, e = gen_expr(rng, 1, vars_by_type)
                if t == "bool":
                    cond.append(e)
                    break
            if not cond:
                cond = ["str.len(loc) |> 1"]
            t, e = gen_expr(rng, 1, vars_by_type)
            if t != "str":
                e = rng.choice(STRS)
            lines.append("    if %s: [" % cond[0])
            lines.append("        loc = loc + %s" % e)
            lines.append("    ]")
    # return expression
    ret_type = rng.choice(["str", "str", "bool", "int"])
    t, e = gen_expr(rng, 3, vars_by_type)
    if t != ret_type:
        while t != ret_type:
            t, e = gen_expr(rng, 2, vars_by_type)
    lines.append("    <~ %s" % e)
    body = "\n".join(lines)
    ret_decl = "str" if ret_type == "str" else ("bool" if ret_type == "bool" else "int")
    src = "func f%d(%s) -> %s: [\n%s\n]\n" % (
        fi, ", ".join(params), ret_decl, body)
    for _ in range(rng.randint(1, 3)):
        args = []
        for t in ptypes:
            if rng.random() < 0.12:
                args.append(rng.choice(["/[1, 2]", "none", '#{"k": 1}', "0"]))
            elif t == "str":
                args.append(rng.choice(STRS))
            elif t == "int":
                args.append(rng.choice(INTS))
            elif t == "float":
                args.append(rng.choice(FLOATS))
            else:
                args.append(rng.choice(BOOLS))
        if rng.random() < 0.3:
            src += "try: [ write(f%d(%s)) ] catch e: [ write(\"E:\" + str.from(e)) ]\n" % (
                fi, ", ".join(args))
        else:
            src += "write(f%d(%s))\n" % (fi, ", ".join(args))
    return src


def main():
    if len(sys.argv) < 3:
        print("usage: sjit_fuzz.py <bloomx> <vmonly> [count] [seed]")
        return 2
    binary, vmonly = sys.argv[1], sys.argv[2]
    count = int(sys.argv[3]) if len(sys.argv) > 3 else 150
    seed = int(sys.argv[4]) if len(sys.argv) > 4 else 1
    rng = random.Random(seed)
    bad = 0
    native_progs = 0
    for i in range(count):
        nf = rng.randint(1, 3)
        src = "".join(gen_program(rng, k) for k in range(nf))
        r = run_program(src, binary, vmonly)
        st = r["stats"] or {}
        if st.get("native", 0) > 0:
            native_progs += 1
        if not r["ok"]:
            bad += 1
            print("FAIL seed=%d case=%d:\n%s\n%s" % (seed, i, src, r["detail"]))
            if bad >= 5:
                break
    print("sjit_fuzz: %d programs, %d mismatches, %d ran native" %
          (count, bad, native_progs))
    if bad == 0 and native_progs == 0:
        print("FAIL: fuzzer never executed natively")
        return 1
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
