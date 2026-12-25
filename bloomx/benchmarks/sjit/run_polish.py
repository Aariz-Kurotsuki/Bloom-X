#!/usr/bin/env python3
"""
run_polish.py — A/B benchmark for the SJIT polish pass (Polish 1-5).

Compares a baseline build (pre-polish, Stage 6d) against the current build
with SJIT off/on and VM-only references.  Engines are interleaved and the
order is rotated each rep; the median wall time is reported.  Every engine
must print the same checksum, and the current SJIT build must run every
kernel natively (stats probe: native > 0, compiled > 0).

Example:
    python3 benchmarks/sjit/run_polish.py --reps 9 \\
        --base-bin /tmp/bx_base --base-vm-bin /tmp/bx_base_vmonly \\
        --bin bloomx --vm-bin /tmp/bx_sjit_vmonly
"""
import argparse
import os
import re
import statistics
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
BX = os.path.join(HERE, "bx")

BENCHES = [
    ("arith", "Polish 4: function with * / % and if/else, 120000 calls"),
    ("floatfn", "Polish 4: function with float/mixed arithmetic + compare, 120000 calls"),
    ("logicfn", "Polish 2: function with short-circuit and/or, 150000 calls"),
    ("replace", "Polish 5: function calling str.replace + len, 100000 calls"),
    ("slice", "Polish 5: function calling list.slice + len, 100000 calls"),
    ("mapaccum", "Polish 4: whole-loop empty-map accumulator, 150000 iterations"),
    ("loopbuiltins", "Polish 4+5: whole-loop str.replace + list.slice + arithmetic, 100000 iterations"),
    ("cyclen", "Polish 3: whole-loop cycle 150000 with map update"),
]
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
                       stderr=subprocess.PIPE, env=env, timeout=120)
    return time.perf_counter() - t0, p.returncode, p.stdout, p.stderr


def probe(binary, path):
    dt, rc, out, err = run_one(binary, path, {"BLOOMX_SJIT": "1",
                                              "BLOOMX_SJIT_STATS": "1"})
    m = STATS_RE.search(err.decode("utf-8", "replace"))
    if rc != 0 or not m:
        return None
    keys = ("entries", "native", "deopt", "errors", "declined", "compiled")
    return dict(zip(keys, (int(x) for x in m.groups())))


def fmt_stats(s):
    if not s:
        return "none"
    return "e=%d n=%d d=%d x=%d dec=%d c=%d" % (
        s["entries"], s["native"], s["deopt"], s["errors"],
        s["declined"], s["compiled"])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default=os.path.join(ROOT, "bloomx"))
    ap.add_argument("--vm-bin", default="/tmp/bx_sjit_vmonly")
    ap.add_argument("--base-bin", required=True)
    ap.add_argument("--base-vm-bin", required=True)
    ap.add_argument("--reps", type=int, default=5)
    ap.add_argument("--markdown", default=None)
    args = ap.parse_args()
    for b in (args.bin, args.vm_bin, args.base_bin, args.base_vm_bin):
        if not os.path.exists(b):
            print("binary not found:", b)
            return 2
    engines = [
        ("base_vm", args.base_vm_bin, {}),
        ("base_jit", args.base_bin, {"BLOOMX_SJIT": "0"}),
        ("base_sjit", args.base_bin, {"BLOOMX_SJIT": "1"}),
        ("cur_vm", args.vm_bin, {}),
        ("cur_jit", args.bin, {"BLOOMX_SJIT": "0"}),
        ("cur_sjit", args.bin, {"BLOOMX_SJIT": "1"}),
    ]
    lines = [
        "reps = %d" % args.reps,
        "| kernel | base vm | base jit | base sjit | cur vm | cur jit | cur sjit "
        "| base jit / cur sjit | base sjit / cur sjit | base stats | cur stats | checksum |",
        "|---|---:|---:|---:|---:|---:|---:|---:|---:|---|---|---|",
    ]
    mismatch = 0
    for name, desc in BENCHES:
        path = os.path.join(BX, name + ".bx")
        bs = probe(args.base_bin, path)
        cs = probe(args.bin, path)
        if not cs or cs["native"] <= 0 or cs["compiled"] <= 0:
            print("FAIL %s did not run natively in current SJIT: stats=%r"
                  % (name, cs))
            return 1
        times = {e[0]: [] for e in engines}
        outs = {}
        for rep in range(args.reps):
            order = engines[rep % len(engines):] + engines[:rep % len(engines)]
            for ename, binary, envx in order:
                dt, rc, out, err = run_one(binary, path, envx)
                if rc != 0:
                    print("FAIL %s/%s rc=%d: %s"
                          % (name, ename, rc, err[:300]))
                    return 1
                times[ename].append(dt)
                outs.setdefault(ename, out)
        if len(set(outs.values())) != 1:
            mismatch += 1
            print("FAIL checksum differs for %s: %r" % (name, outs))
        med = {k: statistics.median(v) * 1000.0 for k, v in times.items()}
        chk = outs["cur_sjit"].decode().strip().replace("\n", ",")
        lines.append(
            "| %s | %.1f | %.1f | %.1f | %.1f | %.1f | %.1f | %.2fx | %.2fx "
            "| %s | %s | %s |"
            % (name, med["base_vm"], med["base_jit"], med["base_sjit"],
               med["cur_vm"], med["cur_jit"], med["cur_sjit"],
               med["base_jit"] / med["cur_sjit"],
               med["base_sjit"] / med["cur_sjit"],
               fmt_stats(bs), fmt_stats(cs), chk))
        print(lines[-1], flush=True)
    if args.markdown:
        with open(args.markdown, "w") as fh:
            fh.write("\n".join(lines) + "\n")
    return 1 if mismatch else 0


if __name__ == "__main__":
    sys.exit(main())
