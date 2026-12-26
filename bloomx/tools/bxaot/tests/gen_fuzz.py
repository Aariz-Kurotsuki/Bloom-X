#!/usr/bin/env python3
"""Deterministic differential fuzzer: bxaot native binaries vs Bloom-X VM.

Generates random programs in the bxaot statically typed subset (Bloom-X
syntax), compiles each with bxaot, runs both the native ELF and
`bloomx --no-cache`, and compares stdout plus success/failure status.

Same seed -> same programs.  Exit status 0 only if every program matches;
on mismatch the failing source is printed.  This is a test tool only and
is not part of the compiler.
"""
import argparse
import os
import random
import subprocess
import sys
import tempfile


FUNCS = """func f0(a: int, b: int) -> int: [
  <~ a * 2 - b + 5
]
func f1(n: int) -> int: [
  letx t: 0
  cycle each v in /[1, 2, 3]: [ t = t + v * n ]
  <~ t
]
func f2(s: str) -> str: [
  <~ s + "-"
]
func f3(l: list) -> int: [
  letx t: 0
  cycle each v in l: [ t = t + v ]
  <~ t
]
"""

STRS = ['""', '"a"', '"bc"', '"xyz"', '"hello"', '"A-B"']


def paren_int(v):
    return "(" + str(v) + ")" if v < 0 else str(v)


class Gen:
    def __init__(self, seed):
        self.r = random.Random(seed)
        self.unique = 0

    def fresh(self, prefix):
        self.unique += 1
        return "%s%d" % (prefix, self.unique)

    def int_atom(self, scope):
        r = self.r
        choices = [paren_int(r.randint(-30, 60)),
                   paren_int(r.randint(-5, 12))]
        if scope["ints"]:
            choices += scope["ints"] * 2
        if r.random() < 0.25:
            choices.append("list.len(%s)" % r.choice(scope["lists"]))
        if r.random() < 0.2:
            choices.append("str.len(%s)" % r.choice(scope["strs"]))
        if r.random() < 0.15:
            choices.append("str.bytes(%s)" % r.choice(scope["strs"]))
        if r.random() < 0.15:
            choices.append("f3(%s)" % r.choice(scope["lists"]))
        return r.choice(choices)

    def int_expr(self, scope, depth):
        r = self.r
        if depth <= 0:
            return self.int_atom(scope)
        kind = r.randrange(12)
        if kind in (0, 1, 2):
            return "(%s + %s)" % (self.int_expr(scope, depth - 1),
                                  self.int_expr(scope, depth - 1))
        if kind == 3:
            return "(%s - %s)" % (self.int_expr(scope, depth - 1),
                                  self.int_atom(scope))
        if kind == 4:
            return "(%s * %s)" % (self.int_expr(scope, depth - 1),
                                  paren_int(r.randint(-4, 6)))
        if kind == 5:
            return "(%s / %s)" % (self.int_expr(scope, depth - 1),
                                  str(r.randint(1, 9)))
        if kind == 6:
            return "(%s %% %s)" % (self.int_expr(scope, depth - 1),
                                   str(r.randint(1, 9)))
        if kind == 7:
            return "(-%s)" % self.int_atom(scope)
        if kind == 8:
            return "f0(%s, %s)" % (self.int_expr(scope, depth - 1),
                                   self.int_atom(scope))
        if kind == 9:
            return "f1(%s)" % paren_int(r.randint(-3, 4))
        if kind == 10 and scope["lists"]:
            lst = r.choice(scope["lists"])
            if r.random() < 0.5:
                return "%s[0]" % lst
            return "%s[%s]" % (lst, paren_int(r.randint(-3, 3)))
        if kind == 11 and scope["strs"]:
            return "str.bytes(%s)" % r.choice(scope["strs"])
        return self.int_atom(scope)

    def str_expr(self, scope, depth):
        r = self.r
        if depth <= 0 or r.random() < 0.4:
            choices = list(STRS) + scope["strs"] * 2
            return r.choice(choices)
        kind = r.randrange(4)
        if kind == 0:
            return "(%s + %s)" % (self.str_expr(scope, depth - 1),
                                  r.choice(STRS))
        if kind == 1:
            return "f2(%s)" % self.str_expr(scope, depth - 1)
        return r.choice(STRS)

    def bool_expr(self, scope, depth):
        r = self.r
        if depth <= 0:
            choices = ["true", "false"]
            choices += scope["bools"]
            choices.append("(%s == %s)" % (self.int_atom(scope), self.int_atom(scope)))
            choices.append("(%s <| %s)" % (self.int_atom(scope), self.int_atom(scope)))
            return r.choice(choices)
        kind = r.randrange(12)
        if kind < 4:
            op = r.choice(["<|", "|>", "<=", ">=", "==", "!="])
            return "(%s %s %s)" % (self.int_expr(scope, depth - 1), op,
                                   self.int_expr(scope, depth - 1))
        if kind == 4:
            return "(%s == %s)" % (self.str_expr(scope, depth - 1),
                                   self.str_expr(scope, depth - 1))
        if kind == 5:
            return "(%s != %s)" % (self.str_expr(scope, depth - 1),
                                   self.str_expr(scope, depth - 1))
        if kind == 6:
            lst = r.choice(scope["lists"])
            if r.random() < 0.5:
                return "(%s == %s)" % (lst, lst)
            return "(%s != /[%d])" % (lst, r.randint(0, 5))
        if kind == 7:
            return "(not %s)" % self.bool_expr(scope, depth - 1)
        if kind == 8:
            return "(%s and %s)" % (self.bool_expr(scope, depth - 1),
                                    self.bool_expr(scope, depth - 1))
        if kind == 9:
            return "(%s or %s)" % (self.bool_expr(scope, depth - 1),
                                   self.bool_expr(scope, depth - 1))
        if kind == 10:
            return "true"
        return "false"

    def body(self, scope, depth, nstmts, counters):
        return "\n".join(self.stmt(scope, depth, counters) for _ in range(nstmts))

    def block(self, scope, depth, nstmts, counters):
        return "[\n" + self.body(scope, depth, nstmts, counters) + "\n]"

    def stmt(self, scope, depth, counters):
        r = self.r
        choices = ["write", "write", "assign", "if", "cycle_n", "cycle_each",
                   "push", "pop", "str_ops", "len_write"]
        if counters["loop"] < 2:
            choices += ["while", "while"]
        kind = r.choice(choices)
        if kind == "write":
            n = r.randint(1, 3)
            args = []
            for _ in range(n):
                t = r.randrange(5)
                if t == 0:
                    args.append(self.int_expr(scope, 2))
                elif t == 1:
                    args.append(self.bool_expr(scope, 1))
                elif t == 2:
                    args.append(self.str_expr(scope, 1))
                elif t == 3:
                    args.append(r.choice(scope["lists"]))
                else:
                    args.append(self.int_expr(scope, 1))
            return "write(%s)" % ", ".join(args)
        if kind == "assign":
            # Only top-level i* variables are assignable; loop counters and
            # cycle-each values stay fixed so generated loops always finish.
            v = r.choice(scope["assign"])
            return "%s = %s" % (v, self.int_expr(scope, 2))
        if kind == "if":
            if depth <= 0:
                return "write(%s)" % self.bool_expr(scope, 1)
            b = scope["bools"] + [v for v in scope["ints"]]
            return "if %s: %s else: %s" % (
                self.bool_expr(scope, 1),
                self.block(scope, depth - 1, r.randint(1, 2), counters),
                self.block(scope, depth - 1, r.randint(1, 2), counters))
        if kind == "cycle_n":
            n = r.randint(0, 2)
            return "cycle %d: %s" % (n, self.block(scope, depth - 1,
                                                   r.randint(1, 2), counters))
        if kind == "while":
            w = self.fresh("w")
            inner = dict(scope)
            inner["ints"] = scope["ints"] + [w]
            n = r.randint(0, 4)
            counters["loop"] += 1
            pos = r.randint(0, 1)
            stmts = []
            if pos == 0:
                stmts.append("%s = %s + 1" % (w, w))
            for _ in range(r.randint(1, 2)):
                stmts.append(self.stmt(inner, max(depth - 1, 0), counters))
            if pos == 1:
                stmts.append("%s = %s + 1" % (w, w))
            counters["loop"] -= 1
            return "letx %s: 0\ncycle while %s <| %d: [\n%s\n]" % (
                w, w, n, "\n".join(stmts))
        if kind == "cycle_each":
            idx = self.fresh("n")
            val = self.fresh("v")
            inner = dict(scope)
            inner["ints"] = scope["ints"] + [val]
            counters["loop"] += 1
            body = self.stmt(inner, max(depth - 1, 0), counters)
            counters["loop"] -= 1
            if r.random() < 0.5:
                src = r.choice(scope["lists"] + ["/[%d, %d, %d]" % (
                    r.randint(-9, 9), r.randint(-9, 9), r.randint(-9, 9))])
                return "cycle each %s, %s in %s: [\nwrite(%s, %s)\n%s\n]" % (
                    idx, val, src, idx, val, body)
            src = r.choice(scope["lists"] + ["/[%d, %d]" % (
                r.randint(-9, 9), r.randint(-9, 9))])
            return "cycle each %s in %s: [\nwrite(%s)\n%s\n]" % (
                val, src, val, body)
        if kind == "push":
            lst = r.choice(scope["lists"])
            return "list.push(%s, %s)" % (lst, self.int_expr(scope, 1))
        if kind == "pop":
            lst = r.choice(scope["lists"])
            return "if list.len(%s) |> 0: [\nwrite(list.pop(%s))\n]" % (lst, lst)
        if kind == "str_ops":
            s = r.choice(scope["strs"])
            if r.random() < 0.5:
                return "write(str.len(%s), str.bytes(%s), %s)" % (s, s, s)
            return "if str.len(%s) |> 0: [\nwrite(%s[0], %s[-1])\n]" % (s, s, s)
        if kind == "len_write":
            lst = r.choice(scope["lists"])
            if r.random() < 0.5:
                return "write(list.len(%s))" % lst
            return "if list.len(%s) |> 0: [\n%s[0] = %s\nwrite(%s)\n]" % (
                lst, lst, self.int_expr(scope, 1), lst)
        return "write(%s)" % self.int_expr(scope, 1)


def gen_program(seed):
    g = Gen(seed)
    r = g.r
    scope = {
        "ints": ["i0", "i1", "i2"],
        "assign": ["i0", "i1", "i2"],
        "lists": ["l0", "l1"],
        "strs": ["s0", "s1"],
        "bools": ["b0", "b1"],
    }
    parts = [FUNCS]
    parts.append("letx i0: 3\nletx i1: -2\nletx i2: 7")
    parts.append("letx l0: /[1, 2, 3]\nletx l1: /[4, 5]")
    parts.append('letx s0: "ab"\nletx s1: "xyz"')
    parts.append("letx b0: true\nletx b1: false")
    counters = {"loop": 0}
    n = r.randint(5, 11)
    for _ in range(n):
        parts.append(g.stmt(scope, 1, counters))
    # Occasionally force a runtime trap at the very end so both sides must
    # have produced identical stdout before failing.
    if r.random() < 0.15:
        parts.append("write(%s / 0)" % g.int_atom(scope))
    return "\n".join(parts) + "\n"


def run(cmd, cwd):
    try:
        return subprocess.run(cmd, cwd=cwd, stdout=subprocess.PIPE,
                              stderr=subprocess.PIPE, timeout=20)
    except subprocess.TimeoutExpired:
        return None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bxaot", required=True)
    ap.add_argument("--bloomx", required=True)
    ap.add_argument("--seed", type=int, default=20261227)
    ap.add_argument("--count", type=int, default=20)
    ap.add_argument("--keep", action="store_true",
                    help="keep generated files in the temporary directory")
    args = ap.parse_args()

    bxaot = os.path.abspath(args.bxaot)
    bloomx = os.path.abspath(args.bloomx)
    tmp = tempfile.mkdtemp(prefix="bxaot-fuzz.")
    passed = 0
    failed = 0
    try:
        for i in range(args.count):
            seed = args.seed + i
            src = gen_program(seed)
            bx = os.path.join(tmp, "p%d.bx" % seed)
            outbin = os.path.join(tmp, "p%d" % seed)
            with open(bx, "w", encoding="utf-8") as f:
                f.write(src)
            c = run([bxaot, "-o", outbin, bx], tmp)
            if c is None or c.returncode != 0:
                failed += 1
                print("fuzz: seed %d: compile failed: %s" %
                      (seed, (c.stderr.decode("utf-8", "replace") if c else "timeout").strip()[:200]))
                if failed <= 3:
                    print(src)
                continue
            a = run([outbin], tmp)
            v = run([bloomx, "--no-cache", bx], tmp)
            if a is None or v is None:
                failed += 1
                print("fuzz: seed %d: timeout" % seed)
                continue
            aok = a.returncode == 0
            vok = v.returncode == 0
            err_text = v.stderr.decode("utf-8", "replace")
            if "error[E1" in err_text or "error[E2" in err_text:
                failed += 1
                print("fuzz: seed %d: generated program rejected by the VM: %s" %
                      (seed, err_text.splitlines()[0][:200] if err_text else ""))
                if failed <= 3:
                    print(src)
                continue
            if aok != vok:
                failed += 1
                print("fuzz: seed %d: status mismatch (aot %d, vm %d)" %
                      (seed, a.returncode, v.returncode))
                if failed <= 3:
                    print(src)
                continue
            if not aok:
                if a.returncode != 70:
                    failed += 1
                    print("fuzz: seed %d: runtime error exit %d (expected 70)" %
                          (seed, a.returncode))
                    continue
            if a.stdout != v.stdout:
                failed += 1
                print("fuzz: seed %d: stdout mismatch (aot vs vm)" % seed)
                if failed <= 3:
                    print(src)
                    print("aot:", repr(a.stdout[:300]))
                    print("vm :", repr(v.stdout[:300]))
                continue
            passed += 1
    finally:
        if not args.keep:
            import shutil
            shutil.rmtree(tmp, ignore_errors=True)
        else:
            print("kept:", tmp)
    print("fuzz: %d passed, %d failed (seed base %d)" %
          (passed, failed, args.seed))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
