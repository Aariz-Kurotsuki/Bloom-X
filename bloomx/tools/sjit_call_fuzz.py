#!/usr/bin/env python3
"""sjit_call_fuzz.py — differential fuzzer over Stage 5a/5b inline calls.

Generates random programs with a `tag` (str) + `n` (int) caller (so the JIT
declines and SJIT gets the call) that invoke one or two pure leaf callees
with str/int/bool/list/map parameters and results.  Callee bodies use random
mixes of the SJIT-supported subset only: str.upper/lower/trim, str.from,
str.repeat (non-negative counts), str.split/join, str.starts_with/ends_with/
index, string + / comparisons, len, list.push/pop/sort/first/last, map writes/
map.del/map.keys/map.vals/map.has, if-statements without returns and letx
locals.  Some programs rebind the callee name to a second leaf function of
the same signature between two caller invocations (exercising entry-requirement
deopt), and some pass a callee through a local variable or nested argument
position.

Stage 5b: the caller randomly calls the helper directly (`f1(...)`), through
a function-valued parameter (`func caller(op, ...)` with `op(...)`, invoked
with f1 and f2 identities) or through a `letx g: f1` local function alias
(`g(...)`), with and without a top-level rebind of f1 between calls.

Every program is run on three engines — VM-only, JIT-only (BLOOMX_SJIT=0) and
JIT+SJIT (BLOOMX_SJIT=1) — and stdout, stderr (stats line stripped) and exit
status must be byte-identical across all three.  The stats invariant must
hold, and the batch must actually execute compiled native calls (so a silent
regression to all-VM is caught).

Usage: tools/sjit_call_fuzz.py <bloomx> <vmonly> [count] [seed]
"""
import os
import random
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from sjit_harness import run_bin, split_stats, check_relation

STRS = ['"a"', '"bb"', '"xyz"', '"Hi"', '"  pad  "', '""']
INTS = ["0", "1", "2", "3", "5"]
SEPS = ['","', '":"', '"|"', '"-"']


def gen_program(rng):
    L = []

    # Signature: 2-3 parameters drawn from str/list/map/int; first is always
    # usable by the caller (no undefined names).
    nparams = rng.randint(1, 3)
    ptypes = [rng.choice(["str", "list", "map", "int"])]
    for _ in range(nparams - 1):
        ptypes.append(rng.choice(["str", "list", "map", "int", "bool"]))
    pnames = ["a", "b", "c"][:nparams]

    # Argument expressions the caller can build, per declared type.
    def caller_arg(t, tag_ok=True):
        if t == "str":
            return rng.choice([
                "tag", "str.upper(tag)", "str.lower(tag)", "tag + \"!\"",
                "\"lit\"", "str.trim(tag)", "str.repeat(tag, 2)",
            ])
        if t == "list":
            return rng.choice([
                "str.split(tag, \",\")",
                "/[\"x\", \"y\"]",
                "/[str.upper(tag), \"q\"]",
                "/[\"b\", \"a\", \"b\"]",
            ])
        if t == "map":
            return rng.choice([
                "#{\"a\": 1, \"b\": 2}",
                "#{\"a\": 1, \"c\": 3}",
                "#{\"k\": 0}",
            ])
        if t == "int":
            return rng.choice(["n", "len(tag)", "len(str.split(tag, \",\"))", "0", "3"])
        return rng.choice(["true", "false", "len(tag) |> 1", "n == 2"])

    def str_atom(depth=0):
        r = rng.random()
        if depth < 2 and r < 0.25:
            return "str.upper(" + str_atom(depth + 1) + ")"
        if depth < 2 and r < 0.40:
            return "str.lower(" + str_atom(depth + 1) + ")"
        if depth < 2 and r < 0.50:
            return "str.trim(" + str_atom(depth + 1) + ")"
        if depth < 2 and r < 0.62:
            return "(" + str_atom(depth + 1) + " + " + str_atom(depth + 1) + ")"
        if r < 0.72:
            return "str.repeat(" + rng.choice(["\"ab\"", "a_s", "b_s"]) + ", " + rng.choice(["0", "1", "2"]) + ")"
        if r < 0.82:
            return "str.from(" + int_atom() + ")"
        if r < 0.92:
            return rng.choice(STRS)
        return "a_s"

    def int_atom():
        r = rng.random()
        if r < 0.30:
            return rng.choice(INTS)
        if r < 0.55:
            return "len(" + str_atom(2) + ")"
        if r < 0.70:
            return "len(a_l)"
        if r < 0.85:
            return "len(a_m)"
        if r < 0.95:
            return "len(map.keys(a_m))"
        return "len(map.vals(a_m))"

    def bool_atom():
        r = rng.random()
        if r < 0.20:
            return rng.choice(["true", "false"])
        if r < 0.40:
            return str_atom(1) + " " + rng.choice(["==", "!=", "<|", "|>", "<=", ">="]) + " " + str_atom(1)
        if r < 0.55:
            return "not (" + bool_atom() + ")" if False else "not (" + str_atom(1) + " == " + str_atom(1) + ")"
        if r < 0.70:
            return str(rng.choice(["len(" + str_atom(1) + ")", "len(a_l)", "len(a_m)"])) + \
                   " " + rng.choice(["==", "!=", "<|", "|>", "<=", ">="]) + " " + rng.choice(INTS)
        if r < 0.82:
            return "a_s " + rng.choice(["==", "!=", "<|", "|>", "<=", ">="]) + " " + str_atom(1)
        if r < 0.90:
            return "str.has(a_s, " + rng.choice(STRS) + ")" if False else \
                   "str.starts_with(" + str_atom(1) + ", " + rng.choice(STRS) + ")"
        return str_atom(1) + " " + rng.choice(["==", "!=", "<|", "|>", "<=", ">="]) + " " + str_atom(1)

    use_map = "map" in ptypes
    use_list = "list" in ptypes
    body = []

    # Base string names: callee params get local aliases for the templates:
    # a_s (str param or literal fallback built from a param), a_l (list),
    # a_m (map).
    str_params = [pnames[i] for i, t in enumerate(ptypes) if t == "str"]
    if str_params:
        body.append("    letx a_s: " + str_params[0])
    else:
        body.append('    letx a_s: "s"')
    if not use_list:
        body.append("    letx a_l: /[\"p\", \"q\"]")
    else:
        body.append("    letx a_l: " + pnames[ptypes.index("list")])
    if not use_map:
        body.append("    letx a_m: #{\"a\": 1, \"b\": 2}")
    else:
        body.append("    letx a_m: " + pnames[ptypes.index("map")])

    # Local list work.
    if use_list:
        body.append("    list.push(a_l, " + str_atom() + ")")
        if rng.random() < 0.5:
            body.append("    letx z: list.pop(a_l)")
        if rng.random() < 0.4:
            body.append("    list.sort(a_l)")
    # Local map work.
    if use_map:
        if rng.random() < 0.7:
            body.append("    a_m[\"c\"] = 7")
        if rng.random() < 0.4:
            body.append("    map.del(a_m, " + rng.choice(['"a"', '"b"', '"zz"']) + ")")

    ret = rng.choice(["str", "int", "bool", "list", "map"])
    # Type-specific return skeleton with an optional if-statement mutation.
    if ret == "str":
        body.append("    letx v: " + str_atom())
        if rng.random() < 0.55:
            body.append("    if " + bool_atom() + ": [ v = " + str_atom() + " ]")
        body.append("    <~ v + " + str_atom())
    elif ret == "int":
        body.append("    letx v: " + int_atom())
        if rng.random() < 0.55:
            body.append("    if " + bool_atom() + ": [ v = " + int_atom() + " ]")
        body.append("    <~ v")
    elif ret == "bool":
        body.append("    letx v: " + bool_atom())
        if rng.random() < 0.55:
            body.append("    if " + bool_atom() + ": [ v = " + bool_atom() + " ]")
        body.append("    <~ v")
    elif ret == "list":
        body.append("    <~ a_l")
    else:
        body.append("    <~ a_m")

    def conv(t, name):
        if t in ("str", "int", "bool"):
            return name if t == "str" else "str.from(" + name + ")"
        if t == "list":
            return "str.join(" + name + ", " + rng.choice(SEPS) + ")"
        return "str.join(map.keys(" + name + "), " + rng.choice(SEPS) + ")"

    def callee(name):
        ps = ", ".join("%s" % p for p in pnames)
        ls = ["func %s(%s) -> %s: [" % (name, ps, ret)] + body + ["]"]
        return ls

    L += callee("f1")
    rebind = rng.random() < 0.55
    if rebind:
        # second callee: same signature, slightly different body
        body2 = list(body)
        for i, ln in enumerate(body2):
            if ln.strip().startswith("<~"):
                if ret == "str":
                    body2[i] = "    <~ " + str_atom() + " + \"~\""
                elif ret in ("list", "map"):
                    body2[i] = ln  # same value shape; returned alias is fine
                break
        save = body
        if ret == "str":
            body = body2
        L += callee("f2")
        body = save

    # Stage 5b: sometimes call through a function-valued parameter (`op`) or
    # a letx local function alias (`g`), besides the plain direct name `f1`.
    mode = rng.choice(["direct", "direct", "param", "param", "alias"])
    cname = "op" if mode == "param" else "g" if mode == "alias" else "f1"
    args = ", ".join(caller_arg(t) for t in ptypes)
    if mode == "param":
        L.append("func caller(op, tag, n) -> str: [")
    else:
        L.append("func caller(tag, n) -> str: [")
    L.append("    letx out: \"\"")
    if mode == "alias":
        L.append("    letx g: f1")
    L.append("    letx r1: %s(%s)" % (cname, args))
    L.append("    out = out + " + conv(ret, "r1") + " + \"\\n\"")
    L.append("    letx r2: %s(%s)" % (cname, ", ".join(caller_arg(t) for t in ptypes)))
    L.append("    out = out + " + conv(ret, "r2") + " + \"\\n\"")
    L.append("    <~ out")
    L.append("]")
    if mode == "param":
        L.append("write(caller(f1, \"a,b\", 2))")
        if rebind:
            L.append("write(caller(f2, \"x\", 3))")
            L.append("write(caller(f1, \"y\", 1))")
        else:
            L.append("write(caller(f1, \"hi,there\", 0))")
    else:
        L.append("write(caller(\"a,b\", 2))")
        if rebind:
            L.append("f1 = f2")
            L.append("write(caller(\"x\", 3))")
            if mode == "alias":
                L.append("write(caller(\"y\", 1))")
        else:
            L.append("write(caller(\"hi,there\", 0))")
    return "\n".join(L) + "\n"



def gen_closure_program(rng):
    """Stage 5c: a factory closure that reads/writes a captured factory
    parameter (and sometimes a module-level variable), called directly,
    through a letx alias or through a function-valued parameter, with an
    optional rebind to a second closure instance between calls."""
    pre1 = rng.choice(['"p:"', '"<"', '""', '"pre-"'])
    pre2 = rng.choice(['"q:"', '">"', '"alt-"'])
    mode = rng.choice(["direct", "direct", "alias", "param"])
    writes = rng.random() < 0.5
    use_mod = rng.random() < 0.4
    L = []
    if use_mod:
        L.append('letx gv: %s' % rng.choice(['"m:"', '"["', '"g"']))
    L.append('func make(pre) -> func: [')
    L.append('    <~ func(x) -> str: [')
    L.append('        letx t: pre + x')
    if use_mod:
        L.append('        gv = gv + x')
    if writes:
        L.append('        pre = t + %s' % rng.choice(['"!"', '":"', '""']))
    op = rng.choice(['t', 'str.upper(t)', 'str.lower(t)', 't + "?"'])
    if writes:
        L.append('        <~ pre + %s' % rng.choice(['"|"', '""']))
    else:
        L.append('        <~ %s' % op)
    L.append('    ]')
    L.append(']')
    L.append('letx c1: make(%s)' % pre1)
    if mode == "param":
        L.append('letx c2: make(%s)' % pre2)
        L.append('func caller(op, tag, n) -> str: [')
        L.append('    letx a: op(tag)')
        L.append('    letx b: op("z")')
        L.append('    <~ a + "/" + b + "|" + str.from(n)')
        L.append(']')
        L.append('write(caller(c1, "a", 1))')
        L.append('write(caller(c2, "b", 2))')
        L.append('write(caller(c1, "c", 3))')
    else:
        L.append('func caller(tag, n) -> str: [')
        if mode == "alias":
            L.append('    letx f: c1')
            cn = "f"
        else:
            cn = "c1"
        L.append('    letx a: %s(tag)' % cn)
        L.append('    letx b: %s("z")' % cn)
        L.append('    <~ a + "/" + b + "|" + str.from(n)')
        L.append(']')
        L.append('write(caller("a", 1))')
        if rng.random() < 0.5:
            L.append('c1 = make(%s)' % pre2)
            L.append('write(caller("b", 2))')
        if use_mod:
            L.append('write(gv)')
    return "\n".join(L) + "\n"


def gen_capture_stress(rng):
    """Stage 5c stress: closures capturing a factory parameter and/or a
    module variable, with two closure instances, caller reads/writes of the
    module variable around the call (same name/slot aliasing and shadowing
    with a factory parameter of the same name), direct/alias/param call
    shapes, optional reassignment of the closure binding, and optional
    error-after-writes caught at top level."""
    mode = rng.choice(["reads", "writes", "shadow", "param", "error"])
    pre = rng.choice(['"p:"', '"<"', '""'])
    pre2 = rng.choice(['"q:"', '">"'])
    modv = rng.choice(['"m:"', '"["', '"G"'])
    L = []
    L.append('letx g1: %s' % modv)
    if mode == "shadow":
        # factory parameter shadows the module variable name: distinct slots
        L.append('func make(g1) -> func: [')
        L.append('    <~ func(x) -> str: [')
        L.append('        letx t: g1 + x')
        if rng.random() < 0.6:
            L.append('        g1 = t + "!"')
        L.append('        <~ t + ":" + g1')
        L.append('    ]')
        L.append(']')
    else:
        L.append('func make(pre) -> func: [')
        L.append('    <~ func(x) -> str: [')
        L.append('        letx t: pre + x')
        if rng.random() < 0.5:
            L.append('        g1 = g1 + x')
        if rng.random() < 0.6:
            L.append('        pre = t + "!"')
        if mode == "error":
            L.append('        letx bad: /["e"]')
            L.append('        letx boom: bad[3]')
        L.append('        <~ t + ":" + pre')
        L.append('    ]')
        L.append(']')
    L.append('letx c1: make(%s)' % pre)
    if mode == "param":
        L.append('letx c2: make(%s)' % pre2)
        L.append('func apply(op, x) -> str: [')
        if rng.random() < 0.5:
            L.append('    letx before: g1')
        L.append('    letx r: op(x)')
        if rng.random() < 0.5:
            L.append('    letx after: g1')
            L.append('    <~ before + "|" + r + "|" + after')
        else:
            L.append('    <~ r')
        L.append(']')
        L.append('write(apply(c1, "a"))')
        L.append('write(apply(c2, "b"))')
        L.append('write(apply(c1, "c"))')
    elif mode == "shadow":
        L.append('func caller(x, n) -> str: [')
        if rng.random() < 0.7:
            L.append('    letx f: c1')
            cn = "f"
        else:
            cn = "c1"
        L.append('    letx a: g1')
        L.append('    letx r: %s(x)' % cn)
        L.append('    letx b: g1')
        L.append('    <~ a + "|" + r + "|" + b + "|" + str.from(n)')
        L.append(']')
        L.append('write(caller("a", 1))')
        L.append('write(caller("b", 2))')
        L.append('write(g1)')
    elif mode == "writes":
        L.append('func caller(x) -> str: [')
        if rng.random() < 0.5:
            L.append('    letx f: c1')
            cn = "f"
        else:
            cn = "c1"
        L.append('    g1 = "o1"')
        L.append('    letx r: %s(x)' % cn)
        L.append('    g1 = "o2"')
        L.append('    <~ r + "|" + g1')
        L.append(']')
        L.append('write(caller("a"))')
        if rng.random() < 0.5:
            L.append('c1 = make(%s)' % pre2)
        L.append('write(caller("b"))')
        L.append('write(g1)')
    elif mode == "error":
        L.append('func caller(x) -> str: [')
        if rng.random() < 0.5:
            L.append('    letx f: c1')
            cn = "f"
        else:
            cn = "c1"
        L.append('    <~ %s(x)' % cn)
        L.append(']')
        L.append('letx out: ""')
        L.append('try: [ out = caller("a") ] catch e: [ out = "caught" ]')
        L.append('write(out)')
        L.append('write(g1)')
    else:  # reads
        L.append('func caller(x, n) -> str: [')
        if rng.random() < 0.5:
            L.append('    letx f: c1')
            cn = "f"
        else:
            cn = "c1"
        L.append('    letx a: g1')
        L.append('    letx r: %s(x)' % cn)
        L.append('    letx b: g1')
        L.append('    <~ a + "|" + r + "|" + b + "|" + str.from(n)')
        L.append(']')
        L.append('write(caller("a", 1))')
        L.append('write(caller("b", 2))')
        L.append('write(g1)')
    return "\n".join(L) + "\n"

def one(binary, vmonly, src):
    with tempfile.NamedTemporaryFile("w", suffix=".bx", delete=False) as f:
        f.write(src)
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
        det.append("stdout differs:\n--vm\n%s\n--jit\n%s\n--sjit\n%s" %
                   (vm[1].decode("utf-8", "replace"),
                    jit[1].decode("utf-8", "replace"),
                    sj[1].decode("utf-8", "replace")))
    if not (vm[2] == jerr == serr):
        det.append("stderr differs:\n--vm\n%s\n--jit\n%s\n--sjit\n%s" %
                   (vm[2].decode("utf-8", "replace"),
                    jerr.decode("utf-8", "replace"),
                    serr.decode("utf-8", "replace")))
    if not check_relation(jst) or not check_relation(sst):
        det.append("stats relation broken: jit=%r sjit=%r" % (jst, sst))
    return det, sst


def main():
    if len(sys.argv) < 3:
        print("usage: sjit_call_fuzz.py <bloomx> <vmonly> [count] [seed]")
        return 2
    binary, vmonly = sys.argv[1], sys.argv[2]
    count = int(sys.argv[3]) if len(sys.argv) > 3 else 150
    seed = int(sys.argv[4]) if len(sys.argv) > 4 else 1
    rng = random.Random(seed)
    bad = 0
    tot = dict(entries=0, native=0, deopt=0, errors=0, declined=0, compiled=0)
    native_progs = 0
    deopt_progs = 0
    for i in range(count):
        r = rng.random()
        if r < 0.22:
            src = gen_capture_stress(rng)
        elif r < 0.50:
            src = gen_closure_program(rng)
        else:
            src = gen_program(rng)
        det, st = one(binary, vmonly, src)
        if det:
            bad += 1
            print("FAIL case %d:\n%s\n--- source ---\n%s" %
                  (i, "\n".join(det), src))
            if bad >= 5:
                break
        if st:
            for k in tot:
                tot[k] += st.get(k, 0)
            if st.get("native", 0) > 0:
                native_progs += 1
            if st.get("deopt", 0) > 0:
                deopt_progs += 1
    print("sjit_call_fuzz: %d programs, %d mismatches, %d ran native, %d deopted, totals %r" %
          (count, bad, native_progs, deopt_progs, tot))
    if bad == 0 and count > 0:
        if tot["native"] == 0:
            print("FAIL: no call program ran natively")
            return 1
        if tot["compiled"] == 0:
            print("FAIL: no call specialization compiled")
            return 1
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
