#!/usr/bin/env python3
"""
run.py — SJIT benchmarks: Stage 1 string, Stage 3 list, Stage 4 map and
Stage 5a direct-call functions.

Each kernel calls a function with a `str` parameter from a top-level
`cycle while` loop; the JIT declines the call and SJIT owns the function body
(the loop itself stays VM/JIT), so the speedup comes from running the function
natively plus skipping the callee frame/env setup.

Engines (interleaved, rotating order each rep):
  vm    pure bytecode VM        (-DBLOOMX_JIT_FASTPATH=0 build)
  jit   normal build, BLOOMX_SJIT=0
  sjit  normal build, BLOOMX_SJIT=1
Prints the median, min-max and checksum; the checksum must be identical
across all engines (verified, not just reported).  With --stage3 the list
kernels run as their own section, the copy-on-write alias variant is kept in
a separate row (never averaged into the others), the Stage 1 string kernels
are re-run as a regression section, and every kernel is probed first to
assert the SJIT engine actually ran it natively (native>0, compiled>0).
With --stage4 the map kernels run as their own section, followed by the
Stage 3 list and Stage 1 string kernels as regression sections.
With --stage5 the direct-call kernels (inlined leaf callees, nested argument
calls, COW list/map callee) run as their own section, followed by Stage 4
map, Stage 3 list and Stage 1 string kernels as regression sections.
With --stage5b the function-variable kernels (call through a function-valued
parameter with two alternating helper identities, call through a letx local
function alias) run as their own section, followed by the Stage 5a
direct-call kernels and the Stage 4/3/1 regression sections.

Usage:
    python3 benchmarks/sjit/run.py
    python3 benchmarks/sjit/run.py --stage3 --reps 9 --vm-bin /tmp/bx_sjit_vmonly
    python3 benchmarks/sjit/run.py --stage4 --reps 9 --vm-bin /tmp/bx_sjit_vmonly
    python3 benchmarks/sjit/run.py --stage5 --reps 9 --vm-bin /tmp/bx_sjit_vmonly
    python3 benchmarks/sjit/run.py --stage5b --reps 9 --vm-bin /tmp/bx_sjit_vmonly
"""
import argparse
import os
import re
import statistics
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))          # bloomx/
BENCHES = [
    ("greet",     "concat + upper + if len, 200000 calls"),
    ("case",      "trim + upper + lower + concat, 150000 calls"),
    ("compare",   "two string <| comparisons + == + if, 400000 calls"),
    ("splitjoin", "split + join + concat, 80000 calls"),
    ("repeat",    "str.repeat + len, 200000 calls"),
    ("from",      "str.from(i/f/b) + concat, 100000 calls"),
]
STAGE3_BENCHES = [
    ("listread", "literal list reads: [0]/[3]/first/last/[-1] + concat, 150000 calls"),
    ("listmut",  "literal + push/write/sort/pop + join, 60000 calls"),
    ("listcow",  "COW-alias variant: 3-way alias, push/sort/write/pop, 60000 calls"),
]
STAGE4_BENCHES = [
    ("mapread", "literal map reads: m[k]/map.get + concat, 150000 calls"),
    ("mapmut",  "literal + write/del/re-add + keys/vals/join, 60000 calls"),
    ("mapcow",  "COW-alias variant: 3-way alias, write/del/keys, 60000 calls"),
]
STAGE5_BENCHES = [
    ("callstr",   "caller + two inlined str leaf callees, 120000 calls"),
    ("callchain", "nested argument calls: tag(up(s)), 120000 calls"),
    ("callcow",   "inlined list COW + map write callee, 60000 calls"),
]
STAGE5B_BENCHES = [
    ("callparam", "function-valued param call f(s): two helper identities alternating, 120000 calls"),
    ("callalias", "letx function alias f(s) inlined twice per call, 120000 calls"),
]
STAGE5C_BENCHES = [
    ("capread",  "closure reads a captured factory param through a letx alias, 120000 calls"),
    ("capwrite", "closure assigns a captured factory param twice per call, 120000 calls"),
]
STAGE6B_BENCHES = [
    ("loopstr",  "whole-loop native: str.upper/lower/trim + letx + if/else, 120000 iterations"),
    ("looplist", "whole-loop native: list.push + conditional pop, 120000 iterations"),
    ("loopmap",  "whole-loop native: tracked map if/else updates, 120000 iterations"),
]
STAGE6C_BENCHES = [
    ("blockmix", "top-level if block native once: str upper/lower + list.push + map/int updates x30"),
    ("blockstr", "top-level if block native once: 100 str upper/lower steps"),
]
DEFAULT_VM = "/tmp/bx_sjit_vmonly"
STATS_RE = re.compile(
    r"^sjit: entries=(\d+) native=(\d+) deopt=(\d+) errors=(\d+) "
    r"declined=(\d+) compiled=(\d+)$", re.M)


def run_one(binary, path, env_extra):
    env = dict(os.environ)
    env.pop("BLOOMX_SJIT", None)
    env.pop("BLOOMX_SJIT_STATS", None)
    env.update(env_extra)
    t0 = time.perf_counter()
    p = subprocess.run([binary, path], stdout=subprocess.PIPE,
                       stderr=subprocess.PIPE, env=env, timeout=60)
    dt = time.perf_counter() - t0
    return dt, p.returncode, p.stdout, p.stderr


def probe_native(binary, path):
    """Run once with stats and return the parsed stats dict (or None)."""
    dt, rc, out, err = run_one(binary, path, {"BLOOMX_SJIT": "1",
                                              "BLOOMX_SJIT_STATS": "1"})
    m = STATS_RE.search(err.decode("utf-8", "replace"))
    if rc != 0 or not m:
        return None
    keys = ("entries", "native", "deopt", "errors", "declined", "compiled")
    return dict(zip(keys, (int(x) for x in m.groups())))


def run_section(title, benches, args, engines, lines):
    mismatch = 0
    if title:
        lines.append("")
        lines.append("## " + title)
        lines.append("")
    hdr = "| kernel | work | vm med (ms) | jit med (ms) | sjit med (ms) | sjit vs jit | checksum |"
    sep = "|---|---|---:|---:|---:|---:|---|"
    lines += [hdr, sep]
    for name, desc in benches:
        path = os.path.join(HERE, "bx", name + ".bx")
        if (args.stage3 or args.stage4 or args.stage5 or args.stage5b or
                args.stage5c or args.stage6b or args.stage6c):
            st = probe_native(args.bin, path)
            if not st or st["native"] <= 0 or st["compiled"] <= 0:
                print("FAIL %s did not run natively: stats=%r" % (name, st))
                return 1
        times = {e[0]: [] for e in engines}
        outs = {}
        for rep in range(args.reps):
            order = engines[rep % len(engines):] + engines[:rep % len(engines)]
            for ename, binary, envx in order:
                dt, rc, out, err = run_one(binary, path, envx)
                if rc != 0:
                    print("FAIL %s/%s rc=%d: %s" % (name, ename, rc, err[:200]))
                    return 1
                times[ename].append(dt)
                outs.setdefault(ename, out)
        if len(set(outs.values())) != 1:
            mismatch += 1
            print("FAIL checksum differs for %s: %r" % (name, outs))
        med = {k: statistics.median(v) * 1000.0 for k, v in times.items()}
        speed = med["jit"] / med["sjit"] if med["sjit"] > 0 else 0
        chk = outs["sjit"].decode().strip()
        lines.append("| %s | %s | %.1f | %.1f | %.1f | %.2fx | %s |" %
                     (name, desc, med["vm"], med["jit"], med["sjit"], speed, chk))
    return 1 if mismatch else 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default=os.path.join(ROOT, "bloomx"))
    ap.add_argument("--vm-bin", default=DEFAULT_VM)
    ap.add_argument("--reps", type=int, default=9)
    ap.add_argument("--markdown", default=None)
    ap.add_argument("--stage3", action="store_true",
                    help="run the Stage 3 list kernels plus the Stage 1 "
                         "string regression section")
    ap.add_argument("--stage4", action="store_true",
                    help="run the Stage 4 map kernels plus Stage 3 list and "
                         "Stage 1 string regression sections")
    ap.add_argument("--stage5", action="store_true",
                    help="run the Stage 5a direct-call kernels plus Stage 4 "
                         "map, Stage 3 list and Stage 1 string regression "
                         "sections")
    ap.add_argument("--stage5b", action="store_true",
                    help="run the Stage 5b function-variable kernels plus "
                         "Stage 5a direct-call kernels and Stage 4 map, "
                         "Stage 3 list and Stage 1 string regression sections")
    ap.add_argument("--stage6c", action="store_true",
                    help="run the Stage 6c top-level block kernels plus the full "
                         "Stage 6b loop, Stage 5c/5b/5a call and Stage 4/3/1 sweep")
    ap.add_argument("--stage6b", action="store_true",
                    help="run the Stage 6b whole-loop kernels plus Stage 5c/5b/5a "
                         "call kernels and Stage 4/3/1 regression sections")
    ap.add_argument("--stage5c", action="store_true",
                    help="run the Stage 5c closure/capture kernels plus "
                         "Stage 5b/5a call kernels and Stage 4 map, Stage 3 "
                         "list and Stage 1 string regression sections")
    args = ap.parse_args()
    if not os.path.exists(args.vm_bin):
        print("VM-only binary not found: %s (run `make test-sjit-stage0` "
              "or build with -DBLOOMX_JIT_FASTPATH=0)" % args.vm_bin)
        return 2
    engines = [
        ("vm", args.vm_bin, {}),
        ("jit", args.bin, {"BLOOMX_SJIT": "0"}),
        ("sjit", args.bin, {"BLOOMX_SJIT": "1"}),
    ]
    lines = []
    worst = 0
    if args.stage6c:
        lines.append("# SJIT Stage 6c benchmarks (top-level blocks; one-shot) + full Stage 6b/5c/5b/5a/4/3/1 sweep")
        lines.append("")
        lines.append("Engines interleaved, order rotated each rep; median of %d "
                     "runs per engine." % args.reps)
        worst |= run_section("Stage 6c top-level block kernels (one-shot: compile + run)", STAGE6C_BENCHES,
                             args, engines, lines)
        worst |= run_section("Stage 6b whole-loop kernels (regression)", STAGE6B_BENCHES,
                             args, engines, lines)
        worst |= run_section("Stage 5c closure/capture kernels (regression)", STAGE5C_BENCHES,
                             args, engines, lines)
        worst |= run_section("Stage 5b function-variable kernels (regression)", STAGE5B_BENCHES,
                             args, engines, lines)
        worst |= run_section("Stage 5a direct-call kernels (regression)", STAGE5_BENCHES,
                             args, engines, lines)
        worst |= run_section("Stage 4 map kernels (regression)", STAGE4_BENCHES,
                             args, engines, lines)
        worst |= run_section("Stage 3 list kernels (regression)", STAGE3_BENCHES,
                             args, engines, lines)
        worst |= run_section("Stage 1 string kernels (regression)", BENCHES,
                             args, engines, lines)
    elif args.stage6b:
        lines.append("# SJIT Stage 6b benchmarks (whole-loop native) + Stage 5c/5b/5a call and Stage 4/3/1 regression")
        lines.append("")
        lines.append("Engines interleaved, order rotated each rep; median of %d "
                     "runs per engine." % args.reps)
        worst |= run_section("Stage 6b whole-loop kernels", STAGE6B_BENCHES,
                             args, engines, lines)
        worst |= run_section("Stage 5c closure/capture kernels (regression)", STAGE5C_BENCHES,
                             args, engines, lines)
        worst |= run_section("Stage 5b function-variable kernels (regression)", STAGE5B_BENCHES,
                             args, engines, lines)
        worst |= run_section("Stage 5a direct-call kernels (regression)", STAGE5_BENCHES,
                             args, engines, lines)
        worst |= run_section("Stage 4 map kernels (regression)", STAGE4_BENCHES,
                             args, engines, lines)
        worst |= run_section("Stage 3 list kernels (regression)", STAGE3_BENCHES,
                             args, engines, lines)
        worst |= run_section("Stage 1 string kernels (regression)", BENCHES,
                             args, engines, lines)
    elif args.stage5c:
        lines.append("# SJIT Stage 5c benchmarks (closures / captured variables) + Stage 5b/5a call and Stage 4/3/1 regression")
        lines.append("")
        lines.append("Engines interleaved, order rotated each rep; median of %d "
                     "runs per engine." % args.reps)
        worst |= run_section("Stage 5c closure/capture kernels", STAGE5C_BENCHES,
                             args, engines, lines)
        worst |= run_section("Stage 5b function-variable kernels (regression)", STAGE5B_BENCHES,
                             args, engines, lines)
        worst |= run_section("Stage 5a direct-call kernels (regression)", STAGE5_BENCHES,
                             args, engines, lines)
        worst |= run_section("Stage 4 map kernels (regression)", STAGE4_BENCHES,
                             args, engines, lines)
        worst |= run_section("Stage 3 list kernels (regression)", STAGE3_BENCHES,
                             args, engines, lines)
        worst |= run_section("Stage 1 string kernels (regression)", BENCHES,
                             args, engines, lines)
    elif args.stage5b:
        lines.append("# SJIT Stage 5b benchmarks (function-valued params / letx aliases) + Stage 5a direct-call and Stage 4/3/1 regression")
        lines.append("")
        lines.append("Engines interleaved, order rotated each rep; median of %d "
                     "runs per engine." % args.reps)
        worst |= run_section("Stage 5b function-variable kernels", STAGE5B_BENCHES,
                             args, engines, lines)
        worst |= run_section("Stage 5a direct-call kernels (regression)", STAGE5_BENCHES,
                             args, engines, lines)
        worst |= run_section("Stage 4 map kernels (regression)", STAGE4_BENCHES,
                             args, engines, lines)
        worst |= run_section("Stage 3 list kernels (regression)", STAGE3_BENCHES,
                             args, engines, lines)
        worst |= run_section("Stage 1 string kernels (regression)", BENCHES,
                             args, engines, lines)
    elif args.stage5:
        lines.append("# SJIT Stage 5a benchmarks (direct-call inlining) + Stage 4/Stage 3/Stage 1 regression")
        lines.append("")
        lines.append("Engines interleaved, order rotated each rep; median of %d "
                     "runs per engine." % args.reps)
        worst |= run_section("Stage 5a direct-call kernels", STAGE5_BENCHES,
                             args, engines, lines)
        worst |= run_section("Stage 4 map kernels (regression)", STAGE4_BENCHES,
                             args, engines, lines)
        worst |= run_section("Stage 3 list kernels (regression)", STAGE3_BENCHES,
                             args, engines, lines)
        worst |= run_section("Stage 1 string kernels (regression)", BENCHES,
                             args, engines, lines)
    elif args.stage4:
        lines.append("# SJIT Stage 4 benchmarks (map functions) + Stage 3/Stage 1 regression")
        lines.append("")
        lines.append("Engines interleaved, order rotated each rep; median of %d "
                     "runs per engine." % args.reps)
        worst |= run_section("Stage 4 map kernels", STAGE4_BENCHES, args,
                             engines, lines)
        worst |= run_section("Stage 3 list kernels (regression)", STAGE3_BENCHES,
                             args, engines, lines)
        worst |= run_section("Stage 1 string kernels (regression)", BENCHES,
                             args, engines, lines)
    elif args.stage3:
        lines.append("# SJIT Stage 3 benchmarks (list functions) + Stage 1 regression")
        lines.append("")
        lines.append("Engines interleaved, order rotated each rep; median of %d "
                     "runs per engine." % args.reps)
        worst |= run_section("Stage 3 list kernels", STAGE3_BENCHES, args,
                             engines, lines)
        worst |= run_section("Stage 1 string kernels (regression)", BENCHES,
                             args, engines, lines)
    else:
        worst |= run_section(None, BENCHES, args, engines, lines)
    lines.append("")
    lines.append("reps=%d (median of interleaved runs; checksums identical "
                 "across all engines: %s)" % (args.reps, worst == 0))
    text = "\n".join(lines)
    print(text)
    if args.markdown:
        with open(args.markdown, "w") as f:
            f.write(text + "\n")
    return worst


if __name__ == "__main__":
    sys.exit(main())
