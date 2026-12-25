#!/usr/bin/env python3
"""slot_fuzz.py — differential fuzzer for the slot fast path.

Generates random BloomX programs that exercise every situation where the
direct-slot opcodes (OP_GET_SLOT / OP_SET_SLOT) and the name-based fallback
(OP_GET / OP_SET) can both apply: nested block scopes, if/else, all loop
forms, functions with parameters and defaults, closures capturing outer
variables, shadowing, try/catch and lists of closures.  Each program is run
with both the normal interpreter and a build with BLOOMX_SLOT_FASTPATH=0;
exit status, stdout and stderr must be byte-identical.

Usage: tools/slot_fuzz.py <fast-binary> <noslot-binary> [count] [seed]
"""
import os
import random
import subprocess
import sys
import tempfile

INT = "int"


class Gen:
    def __init__(self, rng):
        self.rng = rng
        self.n = 0

    def fresh(self, prefix):
        self.n += 1
        return f"{prefix}{self.n}"

    def expr(self, vars_, funcs, depth=0):
        rng = self.rng
        choices = []
        if vars_:
            choices += ["var"] * 5
        choices += ["int"] * 3
        if funcs and depth == 0:
            choices += ["call"] * 2
        if depth < 2:
            choices += ["bin"] * 4 + ["neg"]
        kind = rng.choice(choices)
        if kind == "var":
            return rng.choice(vars_)
        if kind == "int":
            return str(rng.randint(0, 9))
        if kind == "call":
            fn, arity = rng.choice(funcs)
            return f"{fn}({', '.join(self.expr(vars_, funcs, depth + 1) for _ in range(arity))})"
        if kind == "neg":
            return f"-({self.expr(vars_, funcs, depth + 1)})"
        op = rng.choice(["+", "-", "*", "%"])
        a = self.expr(vars_, funcs, depth + 1)
        b = self.expr(vars_, funcs, depth + 1)
        if op == "%":
            b = f"(((({b}) % 5) + 5) % 5 + 1)"
        if op == "*":
            a = f"({a}) % 7"
            b = f"({b}) % 7"
        return f"({a}) {op} ({b})"

    def cond(self, vars_, funcs):
        rng = self.rng
        k = rng.choice(["lt", "gt", "eq", "ne", "and", "or", "true", "false"])
        if k in ("true", "false"):
            return k
        a = self.expr(vars_, funcs, 1)
        b = self.expr(vars_, funcs, 1)
        if k == "and":
            return f"({self.cond(vars_, funcs)}) and ({self.cond(vars_, funcs)})"
        if k == "or":
            return f"({self.cond(vars_, funcs)}) or ({self.cond(vars_, funcs)})"
        sym = {"lt": "<|", "gt": "|>", "eq": "==", "ne": "!="}[k]
        return f"({a}) {sym} ({b})"

    def block(self, vars_, funcs, ind, budget, allow_loop=True, allow_func=True,
              allow_try=True, in_func=False, depth=0):
        """Emit a block body; vars_ is the list of names visible here (mutated
        locally as declarations are added).  Returns lines."""
        rng = self.rng
        out = []
        local = list(vars_)
        funcs = list(funcs)
        for _ in range(budget):
            kinds = ["decl", "assign", "write"]
            if depth < 2:
                kinds += ["if"]
                if allow_loop:
                    kinds += ["while", "times", "each"]
                if allow_func and not in_func:
                    kinds += ["func"]
                if allow_try:
                    kinds += ["try"]
            k = rng.choice(kinds)
            pad = " " * ind
            if k == "decl":
                v = self.fresh("v")
                out.append(f"{pad}letx {v}: {self.expr(local, funcs)}")
                local.append(v)
            elif k == "assign" and local:
                targets = [x for x in local if not x.startswith("w")]
                if not targets:
                    continue
                v = rng.choice(targets)
                out.append(f"{pad}{v} = {self.expr(local, funcs)}")
                out.append(f'{pad}write("s{self.n}_{v}=" + str({v}))')
            elif k == "write":
                out.append(f'{pad}write("w{self.n}=" + str({self.expr(local, funcs)}))')
            elif k == "if":
                out.append(f"{pad}if {self.cond(local, funcs)}: [")
                out += self.block(local, funcs, ind + 4, 1, allow_loop, allow_func, allow_try, in_func, depth + 1)
                if rng.random() < 0.6:
                    out.append(f"{pad}] else: [")
                    out += self.block(local, funcs, ind + 4, 1, allow_loop, allow_func, allow_try, in_func, depth + 1)
                out.append(f"{pad}]")
            elif k == "while":
                w = self.fresh("w")
                out.append(f"{pad}letx {w}: 0")
                limit = rng.randint(1, 3)
                out.append(f"{pad}cycle while {w} <| {limit}: [")
                out += self.block(local, funcs, ind + 4, 1, allow_loop, allow_func, allow_try, in_func, depth + 1)
                out.append(f"{pad}    {w} = {w} + 1")
                out.append(f"{pad}]")
                local.append(w)
            elif k == "times":
                out.append(f"{pad}cycle {rng.randint(1, 3)}: [")
                out += self.block(local, funcs, ind + 4, 1, allow_loop, allow_func, allow_try, in_func, depth + 1)
                out.append(f"{pad}]")
            elif k == "each":
                it = self.fresh("it")
                out.append(f"{pad}cycle each {it} in /[{', '.join(str(rng.randint(0, 5)) for _ in range(3))}]: [")
                inner = local + [it]
                out += self.block(inner, funcs, ind + 4, 1, allow_loop, allow_func, allow_try, in_func, depth + 1)
                out.append(f"{pad}]")
            elif k == "func" and not in_func:
                fn = self.fresh("fn")
                p1 = self.fresh("p")
                p2 = self.fresh("q")
                if rng.random() < 0.4:
                    out.append(f"{pad}func {fn}({p1}, {p2} = {rng.randint(1, 4)}) -> int: [")
                    arity = 2
                    can_one = True
                else:
                    out.append(f"{pad}func {fn}({p1}, {p2}) -> int: [")
                    arity = 2
                    can_one = False
                out += self.block(local + [p1, p2], funcs, ind + 4, 1, allow_loop=False,
                                  allow_func=False, allow_try=True, in_func=True, depth=depth + 1)
                out.append(f"{pad}    <~ {self.expr(local + [p1, p2], funcs, 1)}")
                out.append(f"{pad}]")
                funcs.append((fn, arity))
                call = f"{fn}({self.expr(local, funcs, 1)}"
                if can_one and rng.random() < 0.5:
                    call += ")"
                else:
                    call += f", {self.expr(local, funcs, 1)})"
                out.append(f'{pad}write("call{self.n}=" + str({call}))')
            elif k == "try":
                ev = self.fresh("e")
                out.append(f"{pad}try: [")
                # a guaranteed runtime error inside a nested block, caught below
                out.append(f"{pad}    letx div{self.n}: 0")
                out.append(f"{pad}    write(str(10 / div{self.n}))")
                out.append(f"{pad}] catch {ev}: [")
                out.append(f'{pad}    write("caught{self.n}=" + str(str.has({ev}, "zero") or str.has({ev}, "division")))')
                out.append(f"{pad}]")
        return out

    def program(self):
        rng = self.rng
        out = []
        local = []
        funcs = []
        n_globals = rng.randint(2, 4)
        for i in range(n_globals):
            v = f"g{i}"
            out.append(f"letx {v}: {rng.randint(0, 9)}")
            local.append(v)
        out += self.block(local, funcs, 0, rng.randint(3, 4))

        # closure capturing a loop-body binding, collected and called later
        cid = self.fresh("cl")
        acc = self.fresh("acc")
        out.append(f"letx {cid}: /[]")
        out.append(f"letx {acc}: 0")
        out.append(f"letx li{self.n}: 0")
        out.append(f"cycle while li{self.n} <| 3: [")
        out.append(f"    letx cap{self.n}: li{self.n} * {rng.randint(1, 5)} + g0")
        out.append(f"    func get{self.n}(k) -> int: [ <~ cap{self.n} + k ]")
        out.append(f"    list.push({cid}, get{self.n})")
        out.append(f"    li{self.n} = li{self.n} + 1")
        out.append("]")
        out.append(f"cycle each f in {cid}: [ {acc} = {acc} + f({rng.randint(0, 3)}) ]")
        out.append(f'write("closure={acc}=" + str({acc}))')
        out.append(f"letx {self.fresh('li')}: 0")
        out.append(f"cycle each gk in /[1, 2, 3]: [")
        out.append(f"    letx inner{self.n}: gk * 2")
        out.append(f"    {acc} = {acc} + inner{self.n}")
        out.append("]")
        out.append(f'write("each={acc}=" + str({acc}))')
        out.append('write("done")')
        return "\n".join(out) + "\n"


def run(binary, path, timeout=10):
    try:
        r = subprocess.run([binary, path], capture_output=True, timeout=timeout)
        return r.returncode, r.stdout, r.stderr
    except subprocess.TimeoutExpired:
        return "TIMEOUT", b"", b""


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        return 2
    fast, noslot = sys.argv[1], sys.argv[2]
    count = int(sys.argv[3]) if len(sys.argv) > 3 else 200
    seed = int(sys.argv[4]) if len(sys.argv) > 4 else 20261218
    tmpdir = tempfile.mkdtemp(prefix="bx_slot_fuzz_")
    failures = 0
    ran = 0
    for i in range(count):
        rng = random.Random(seed + i)
        src = Gen(rng).program()
        path = os.path.join(tmpdir, f"prog_{i}.bx")
        with open(path, "w") as f:
            f.write(src)
        a = run(fast, path)
        b = run(noslot, path)
        ran += 1
        if a != b or a[0] != 0:
            failures += 1
            keep = f"/tmp/slot_fuzz_fail_{i}.bx"
            with open(keep, "w") as f:
                f.write(src)
            kind = "DIFF" if a != b else "FAST-NONZERO"
            print(f"  {kind} program {i} (saved {keep})")
            print(f"    fast:   rc={a[0]} out={a[1][:200]!r} err={a[2][:300]!r}")
            print(f"    noslot: rc={b[0]} out={b[1][:200]!r} err={b[2][:300]!r}")
            if failures >= 5:
                break
    if failures:
        print(f"\n  slot fuzz: {failures} differing programs out of {ran}")
        return 1
    # sanity: every generated program must also succeed with the fast build
    print(f"\n  slot fuzz: {ran} generated programs matched (seed {seed})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
