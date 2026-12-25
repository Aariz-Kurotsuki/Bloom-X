#!/usr/bin/env python3
"""sjit_loop_p3_fuzz.py — differential fuzzer for Polish 3 loop sites.

Generates random programs mixing `cycle N` (literal and variable counts) and
`cycle each` over int/str list literals, captured lists/strings, two-var
(index, value) iteration and UTF-8 strings.  Bodies use the supported v1
subset: int accumulator arithmetic, non-self string concat
(`s = str.upper(s) + R`), occasional Stage 6d self-concat declines,
list.push on captured lists (snapshot + COW), per-loop `letx` body locals,
guarded break/continue, and if/else.  A few loop kinds deliberately decline
to the VM (map iteration, mixed-element lists, @throttle) to keep parity
coverage over the fallback paths.

Every program runs on three engines — VM-only, JIT-only (BLOOMX_SJIT=0) and
JIT+SJIT (BLOOMX_SJIT=1) — and stdout, stderr (stats line stripped) and exit
status must be byte-identical.  The stats invariant must hold and the batch
must actually execute compiled native loops (a silent all-VM fallback fails).

Usage: tools/sjit_loop_p3_fuzz.py <bloomx> <vmonly> [count] [seed]
"""
import os
import random
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from sjit_harness import run_bin, split_stats, check_relation


def gen_program(rng):
    L = [
        'letx s: ""',
        'letx acc: 0',
        'letx xs: /[%s]' % ", ".join(str(rng.randint(0, 5)) for _ in range(rng.randint(1, 4))),
        'letx ws: /["a", "bé", ""]',
    ]
    nloops = rng.randint(1, 4)
    for li in range(nloops):
        cname = "c%d" % li
        tmp = "t%d" % li
        kind = rng.choice([
            "times_lit", "times_var",
            "each_int_lit", "each_int_cap", "each_str_lit", "each_str_cap",
            "each_int_two", "each_str_two", "each_mut", "each_str_var",
            "decl_map", "decl_mixed", "decl_throttle",
        ])
        if kind == "times_lit":
            n = rng.randint(0, 5)
            L.append('letx %s: 0' % cname)
            L.append('cycle %d: [' % n)
            elem_int, elem_str, has_idx = None, None, False
        elif kind == "times_var":
            n = rng.randint(0, 5)
            L.append('letx cnt%d: %d' % (li, n))
            L.append('letx %s: 0' % cname)
            L.append('cycle cnt%d: [' % li)
            elem_int, elem_str, has_idx = None, None, False
        elif kind == "each_int_lit":
            vals = ", ".join(str(rng.randint(0, 5)) for _ in range(rng.randint(1, 3)))
            L.append('letx %s: 0' % cname)
            L.append('cycle each x%d in /[%s]: [' % (li, vals))
            elem_int, elem_str, has_idx = ("x%d" % li), None, False
        elif kind == "each_int_cap":
            L.append('letx %s: 0' % cname)
            L.append('cycle each x%d in xs: [' % li)
            elem_int, elem_str, has_idx = ("x%d" % li), None, False
        elif kind == "each_str_lit":
            lit = rng.choice(['"ab"', '"hé"', '"xyz"', '"aébc"', '""'])
            L.append('letx %s: 0' % cname)
            L.append('cycle each ch%d in %s: [' % (li, lit))
            elem_int, elem_str, has_idx = None, ("ch%d" % li), False
        elif kind == "each_str_cap":
            L.append('letx %s: 0' % cname)
            L.append('cycle each ch%d in ws: [' % li)
            elem_int, elem_str, has_idx = None, ("ch%d" % li), False
        elif kind == "each_str_var":
            L.append('letx ss%d: "héllo"' % li)
            L.append('letx %s: 0' % cname)
            L.append('cycle each ch%d in ss%d: [' % (li, li))
            elem_int, elem_str, has_idx = None, ("ch%d" % li), False
        elif kind == "each_int_two":
            vals = ", ".join(str(rng.randint(0, 5)) for _ in range(rng.randint(1, 3)))
            L.append('letx %s: 0' % cname)
            L.append('cycle each i%d, x%d in /[%s]: [' % (li, li, vals))
            elem_int, elem_str, has_idx = ("x%d" % li), None, True
        elif kind == "each_str_two":
            lit = rng.choice(['"abé"', '"hé"', '"xyz"'])
            L.append('letx %s: 0' % cname)
            L.append('cycle each i%d, ch%d in %s: [' % (li, li, lit))
            elem_int, elem_str, has_idx = None, ("ch%d" % li), True
        elif kind == "each_mut":
            L.append('letx %s: 0' % cname)
            L.append('cycle each x%d in xs: [' % li)
            elem_int, elem_str, has_idx = ("x%d" % li), None, False
        elif kind == "decl_map":
            # Set up the map once, then a VM-declined loop over it.
            if li == 0:
                L.append('letx m0: #{ "a": 1, "b": 2 }')
            L.append('letx %s: 0' % cname)
            L.append('cycle each mk%d in m0: [' % li)
            elem_int, elem_str, has_idx = None, None, False
        elif kind == "decl_mixed":
            L.append('letx mixed%d: /[1, "a", 3]' % li)
            L.append('letx %s: 0' % cname)
            L.append('cycle each z%d in mixed%d: [' % (li, li))
            elem_int, elem_str, has_idx = None, None, False
        else:
            L.append('letx %s: 0' % cname)
            L.append('cycle each @throttle x%d in xs: [' % li)
            elem_int, elem_str, has_idx = ("x%d" % li), None, False

        body = []
        if kind not in ("decl_map", "decl_mixed"):
            body.append('    %s = %s + 1' % (cname, cname))
        nstmts = rng.randint(1, 4)
        for _ in range(nstmts):
            r = rng.random()
            if r < 0.22:
                rhs = str(rng.randint(1, 4))
                if elem_int and rng.random() < 0.7:
                    rhs = elem_int
                body.append('    acc = acc + %s' % rhs)
            elif r < 0.40:
                leaf = rng.choice(['"a"', '"é"', '"z"'])
                if elem_str and rng.random() < 0.6:
                    leaf = elem_str
                if rng.random() < 0.18:
                    body.append('    s = s + %s' % leaf)          # Stage 6d decline
                else:
                    body.append('    s = str.upper(s) + %s' % leaf)
            elif r < 0.52:
                body.append('    letx %s: %d' % (tmp, rng.randint(1, 3)))
                body.append('    acc = acc + %s' % tmp)
            elif r < 0.62:
                body.append('    letx %s: "q"' % tmp)
                body.append('    s = str.upper(s) + %s' % tmp)
            elif r < 0.74:
                body.append('    list.push(xs, %d)' % rng.randint(0, 9))
            elif r < 0.82:
                rlim = rng.randint(1, 4)
                act = rng.choice(['continue', 'break'])
                body.append('    if %s == %d: [ %s ]' % (cname, rlim, act))
                if elem_int and rng.random() < 0.5:
                    body.append('    acc = acc + %s' % elem_int)
            elif r < 0.92:
                if elem_int and rng.random() < 0.5:
                    cond = elem_int
                elif has_idx and rng.random() < 0.5:
                    cond = "i%d" % li
                else:
                    cond = cname
                body.append('    if %s == %d: [ acc = acc + 1 ] else: [ acc = acc + 2 ]'
                            % (cond, rng.randint(0, 3)))
            else:
                if has_idx and rng.random() < 0.6:
                    body.append('    acc = acc + i%d' % li)
                else:
                    body.append('    if acc |> 0: [ acc = acc + 1 ]')
        if has_idx:
            body.append('    acc = acc + i%d' % li)
        L.extend(body)
        L.append(']')

    L += [
        'write(s)',
        'write(acc)',
        'write(str.join(xs, ","))',
    ]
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
        print("usage: sjit_loop_p3_fuzz.py <bloomx> <vmonly> [count] [seed]")
        return 2
    binary, vmonly = sys.argv[1], sys.argv[2]
    count = int(sys.argv[3]) if len(sys.argv) > 3 else 80
    seed = int(sys.argv[4]) if len(sys.argv) > 4 else 1
    rng = random.Random(seed)
    bad = 0
    tot = dict(entries=0, native=0, deopt=0, errors=0, declined=0, compiled=0)
    native_progs = 0
    for i in range(count):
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
    print("sjit_loop_p3_fuzz: %d programs, %d mismatches, %d ran native, totals %r" %
          (count, bad, native_progs, tot))
    if bad == 0 and count > 0:
        if tot["native"] == 0:
            print("FAIL: no loop program ran natively")
            return 1
        if tot["compiled"] == 0:
            print("FAIL: no loop specialization compiled")
            return 1
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
