#!/usr/bin/env python3
"""const_fuzz.py — differential fuzzer for the constant pool (dedupe + wide path).

Generates random BloomX programs whose functions / top-level chunks hold:
  - far more literal *occurrences* than the old 256-entry pool allowed, drawn
    from a small set of distinct values (exercises dedupe);
  - more than 256 *distinct* int / float / string literals in one chunk
    (exercises the OP_CONST16 overflow form);
  - the same for function definitions (OP_CLOSURE16);
  - mixed literal types that must NOT be merged (1 vs 1.0 vs "1", 0.0 vs
    -0.0, strings with escapes, duplicated strings);
and compares byte-for-byte stdout, stderr and exit status between the new
binary and a reference binary (normally the previous revision, built from
git archive).

Usage: tools/const_fuzz.py <new-binary> <vm-only-binary> [count] [seed] [old-ref-binary]
"""
import os
import random
import subprocess
import sys
import tempfile

WORDS = ["alpha", "beta", "gamma", "delta", "x", "", "a b", "tab\\there",
         "line\\nbreak", "quote \\\"q\\\"", "slash \\\\", "0", "1", "true",
         "none", "-0.0", "1.0", "01", "\\u00e9"]


def lit_str(rng, pool):
    if rng.random() < 0.7:
        w = rng.choice(pool["str"])
    else:
        w = "".join(rng.choice("abcdefghijklmnopqrstuvwxyz0123456789 _-") for _ in range(rng.randint(0, 10)))
        if rng.random() < 0.15:
            w = "\\t" + w + "\\n"
    return '"' + w + '"'


def gen_dedupe(rng):
    """>256 literal occurrences, few distinct values — the old failure case."""
    pool = {
        "int": [rng.randint(-50, 50) for _ in range(rng.randint(2, 8))],
        "float": [rng.choice([0.0, -0.0, 1.5, -2.25, 3.0, 100.125]) for _ in range(rng.randint(1, 4))],
        "str": [rng.choice(WORDS) for _ in range(rng.randint(1, 5))],
    }
    out = ["func body(x: int) -> int: [", "  letx t: 0", "  letx s: \"\"", "  letx f: 0.0"]
    for _ in range(rng.randint(260, 340)):
        kind = rng.choice(["int", "int", "int", "str", "float", "cmp"])
        if kind == "int":
            out.append(f"  t = t + {rng.choice(pool['int'])}")
        elif kind == "str":
            out.append(f"  s = {lit_str(rng, pool)}")
            out.append("  t = t + 1")
        elif kind == "float":
            out.append(f"  f = f + {rng.choice(pool['float'])}")
        else:
            out.append(f"  if s == {lit_str(rng, pool)}: [ t = t + 2 ]")
    out += ['  write(t)', '  write(s)', '  write(f)', '  write(type(f))', '  <~ t', ']', 'write(body(1))']
    return "\n".join(out) + "\n"


def gen_wide(rng):
    """>256 distinct literals of mixed types inside one function."""
    n = rng.randint(260, 430)
    ints = []
    seen = set()
    while len(ints) < n:
        v = rng.randint(-100000, 100000)
        if v not in seen:
            seen.add(v)
            ints.append(v)
    out = ["func wide(n: int) -> int: [", "  letx t: 0", "  letx s: \"\"", "  letx f: 0.0"]
    mode = rng.choice(["ints", "strings", "floats", "mixed"])
    for i, v in enumerate(ints):
        if mode == "ints":
            out.append(f"  t = t + {v}")
        elif mode == "floats":
            fv = v / 7.0
            out.append(f"  f = f + {fv!r}")
        elif mode == "strings":
            out.append(f'  t = t + str.len({lit_str(rng, {"str": [f"{w}{i}" for w in WORDS]})})')
        else:
            k = i % 3
            if k == 0:
                out.append(f"  t = t + {v}")
            elif k == 1:
                out.append(f"  f = f + {v / 3.0!r}")
            else:
                out.append(f'  s = "{rng.choice("abcdefgh")}{v}"')
    out += ["  write(t)", "  write(f)", "  write(s)", "  <~ t + n", "]", "write(wide(3))"]
    return "\n".join(out) + "\n"


def gen_wide_strings(rng):
    """>256 distinct string literals in one function (and a closure after them)."""
    n = rng.randint(260, 420)
    out = ["func sw() -> int: [", "  letx s: \"\"", "  letx t: 0"]
    for i in range(n):
        w = "".join(rng.choice("abcdefghijklmnopqrstuvwxyz_0123456789") for _ in range(rng.randint(1, 9)))
        out.append(f'  s = "{w}_{i}"')
        if i % 17 == 0:
            out.append(f'  if s == "{w}_{i}": [ t = t + 1 ]')
    out += ["  write(s)", "  write(t)", "  <~ t", "]", "write(sw())"]
    return "\n".join(out) + "\n"


def gen_wide_closure(rng):
    """Fill a chunk past 256 constants, then define functions (OP_CLOSURE16)."""
    n = rng.randint(258, 300)
    out = ["letx g: 0", "letx s: \"\""]
    for i in range(n):
        if rng.random() < 0.5:
            out.append(f"s = \"v{i}\"")
        else:
            out.append(f"g = g + {i + 100000}")
    out += ["func getg() -> int: [ <~ g ]",
            "func adds(x: int) -> int: [ <~ x + g ]",
            "write(getg())", "write(adds(5))", "write(s)"]
    return "\n".join(out) + "\n"


def gen_typed(rng):
    """Equality edge cases: equal-looking literals of different types / sign."""
    lits = ["0", "0.0", "-0.0", "1", "1.0", "true", "false", '""', '"0"', '"1.0"', '"true"', '" "']
    out = ["letx acc: \"\""]
    for _ in range(rng.randint(260, 300)):
        a, b = rng.choice(lits), rng.choice(lits)
        out.append(f"write(type({a}) + \"|\" + str({b}))")
    out += ["write(0.0)", "write(-0.0)", "write(1.0)", "write(1)", "write(true)", "write(none)",
            'write("0" == 0)', 'write(0.0 == 0)', 'write("" == none)']
    return "\n".join(out) + "\n"


def gen_error(rng):
    """Wide constants + runtime errors (division by zero, bad type compare)."""
    n = rng.randint(260, 290)
    out = ["func bad(x: int) -> int: [", "  letx t: 0"]
    for i in range(n):
        out.append(f"  t = t + {i * 3 + 1}")
    out += ["  <~ t / x", "]",
            "try: [ write(bad(0)) ] catch e: [ write(\"E:\" + e) ]",
            "try: [ write(bad(2)) ] catch e: [ write(\"E:\" + e) ]",
            "write(\"end\")"]
    return "\n".join(out) + "\n"


def gen_small(rng):
    """Under the old 256-entry limit: compares new vs pre-change binary 1:1."""
    n = rng.randint(20, 110)
    out = ["func sm(x: int) -> int: [", "  letx t: x", "  letx s: \"\"", "  letx f: 1.0", "  letx b: true"]
    for _ in range(n):
        k = rng.choice(["int", "float", "str", "bool", "cmp", "list"])
        if k == "int":
            out.append(f"  t = t + {rng.randint(-20, 20)}")
        elif k == "float":
            out.append(f"  f = f + {rng.choice([0.5, -0.5, 0.0, -0.0, 2.25])}")
        elif k == "str":
            out.append(f'  s = {rng.choice([chr(34) + w + chr(34) for w in WORDS])}')
        elif k == "bool":
            out.append(f"  b = {rng.choice(['true', 'false'])}")
        elif k == "cmp":
            out.append(f"  if s == {rng.choice([chr(34) + w + chr(34) for w in WORDS])}: [ t = t + 1 ]")
        else:
            out.append(f"  t = t + list.len(/[{rng.randint(-9, 9)}, {rng.randint(-9, 9)}])")
    out += ["  if b: [ t = t + 1 ]", "  write(t)", "  write(s)", "  write(f)", "  write(b)", "  <~ t", "]", "write(sm(5))"]
    return "\n".join(out) + "\n"


GENS = [gen_dedupe, gen_dedupe, gen_wide, gen_wide, gen_wide_strings,
        gen_wide_closure, gen_typed, gen_error, gen_small, gen_small]


def run(binary, path, timeout=20):
    try:
        r = subprocess.run([binary, path], capture_output=True, timeout=timeout)
        return r.returncode, r.stdout, r.stderr
    except subprocess.TimeoutExpired:
        return "TIMEOUT", b"", b""


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        return 2
    newb, vmonly = sys.argv[1], sys.argv[2]
    count = int(sys.argv[3]) if len(sys.argv) > 3 else 120
    seed = int(sys.argv[4]) if len(sys.argv) > 4 else 20261220
    oldref = sys.argv[5] if len(sys.argv) > 5 else None
    tmpdir = tempfile.mkdtemp(prefix="bx_const_fuzz_")
    failures = 0
    old_checked = 0
    for i in range(count):
        rng = random.Random(seed + i)
        gen = GENS[i % len(GENS)]
        src = gen(rng)
        path = os.path.join(tmpdir, f"prog_{i}.bx")
        with open(path, "w") as f:
            f.write(src)
        a = run(newb, path)
        b = run(vmonly, path)
        if a != b or a[0] != 0:
            failures += 1
            keep = f"/tmp/const_fuzz_fail_{i}.bx"
            with open(keep, "w") as f:
                f.write(src)
            kind = "DIFF" if a != b else "NEW-NONZERO"
            print(f"  {kind} program {i} ({gen.__name__}, saved {keep})")
            print(f"    new:   rc={a[0]} out={a[1][:200]!r} err={a[2][:300]!r}")
            print(f"    vmonly: rc={b[0]} out={b[1][:200]!r} err={b[2][:300]!r}")
            if failures >= 5:
                break
            continue
        # When a reference (pre-change) binary is given, every program it
        # accepts must produce byte-identical output from the new binary.
        if oldref:
            c = run(oldref, path)
            if c[0] == 0:
                old_checked += 1
                if a != c:
                    failures += 1
                    keep = f"/tmp/const_fuzz_fail_{i}.bx"
                    with open(keep, "w") as f:
                        f.write(src)
                    print(f"  REF-DIFF program {i} ({gen.__name__}, saved {keep})")
                    print(f"    new: rc={a[0]} out={a[1][:200]!r} err={a[2][:300]!r}")
                    print(f"    ref: rc={c[0]} out={c[1][:200]!r} err={c[2][:300]!r}")
                    if failures >= 5:
                        break
    if failures:
        print(f"\n  const fuzz: {failures} differing programs out of {count}")
        return 1
    extra = f", {old_checked} also matched the pre-change binary" if oldref else ""
    print(f"\n  const fuzz: {count} generated programs matched (seed {seed}{extra})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
