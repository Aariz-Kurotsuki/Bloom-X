#!/usr/bin/env python3
"""
run.py — full-scale cross-language benchmark harness for BloomX.

Runs the same benchmark program written in several languages, measures wall
time and peak RSS of each child process, verifies that every language produces
the same checksum, and prints a markdown table.

Usage:
    python3 benchmarks/run.py                 # everything, 3 reps (+1 warmup)
    python3 benchmarks/run.py --only 01_loop_sum,03_fib --langs bx,py
    python3 benchmarks/run.py --reps 5 --save benchmarks/results

Only the Python standard library is used.  Runtimes that are not installed are
skipped; C programs are compiled with `gcc -O2` and Rust programs with
`rustc -O` into benchmarks/.build/.
"""

import argparse
import json
import os
import shutil
import statistics
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
# Build outputs live in .build/ by default; BLOOMX_BENCH_BUILD can point them
# elsewhere (e.g. a temp dir) so compiled binaries stay out of the source tree.
BUILD = os.environ.get("BLOOMX_BENCH_BUILD", os.path.join(HERE, ".build"))

# id -> (title, what it stresses)
BENCHMARKS = [
    ("00_startup",  "startup: hello world (median of 15 runs)"),
    ("01_loop_sum", "10M-iteration integer loop (acc += i*2)"),
    ("02_func_call","5M calls to a small function"),
    ("03_fib",      "recursive fib(30)"),
    ("04_ack",      "Ackermann(3, 6)"),
    ("05_sieve",    "sieve of Eratosthenes up to 800,000"),
    ("06_str_concat","string building: 30,000 appends of \"ab\""),
    ("07_str_ops",  "200,000 x (str.replace + str.has)"),
    ("08_list_ops", "800,000 list.push + 800,000 list.pop"),
    ("09_list_sort","sort 200,000 LCG ints (built-in sort)"),
    ("10_quicksort","in-language quicksort of 20,000 ints"),
    ("11_map_ops",  "100,000 string-key map inserts + lookups"),
    ("12_matmul",   "100x100 matrix multiply (floats)"),
    ("13_mandelbrot","300x200 Mandelbrot, 100 max iterations"),
    ("14_json",     "10,000 JSON objects: build, parse, stringify, re-parse"),
    ("15_dispatch", "1,000,000 indirect calls via a function table"),
]

# Languages in display order.  `js` files are run by both node and bun.
LANGS = ["bx", "py", "node", "bun", "perl", "c", "rust"]
LABEL = {"bx": "BloomX", "py": "Python", "node": "Node", "bun": "Bun",
         "perl": "Perl", "c": "C -O2", "rust": "Rust -O"}


def rustc_bin():
    """rustc on PATH, or the usual rustup location (which may not be on PATH)."""
    r = tool("rustc")
    if r:
        return r
    cand = os.path.expanduser("~/.cargo/bin/rustc")
    return cand if os.path.isfile(cand) and os.access(cand, os.X_OK) else None


def tool(name):
    return shutil.which(name)


def have_lang(lang):
    return {
        "bx": os.path.isfile(BLOOMX_BIN) and os.access(BLOOMX_BIN, os.X_OK),
        "py": tool("python3") is not None,
        "node": tool("node") is not None,
        "bun": tool("bun") is not None,
        "perl": tool("perl") is not None,
        "c": tool("gcc") is not None,
        "rust": rustc_bin() is not None,
    }[lang]


BLOOMX_BIN = os.environ.get("BLOOMX_BIN", os.path.join(HERE, "..", "bloomx"))


def c_binary(bid):
    os.makedirs(os.path.join(BUILD, "c"), exist_ok=True)
    src = os.path.join(HERE, "c", bid + ".c")
    out = os.path.join(BUILD, "c", bid)
    if not os.path.isfile(src):
        return None
    if (not os.path.isfile(out)) or os.path.getmtime(out) < os.path.getmtime(src):
        import subprocess
        cmd = ["gcc", "-O2", "-std=c99", "-o", out, src, "-lm"]
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode != 0:
            print("  [c build failed] " + r.stderr.strip().splitlines()[0], file=sys.stderr)
            return None
    if not os.access(out, os.X_OK):
        os.chmod(out, 0o755)
    return out


def rust_binary(bid):
    os.makedirs(os.path.join(BUILD, "rust"), exist_ok=True)
    src = os.path.join(HERE, "rs", bid + ".rs")
    out = os.path.join(BUILD, "rust", bid)
    if not os.path.isfile(src):
        return None
    if (not os.path.isfile(out)) or os.path.getmtime(out) < os.path.getmtime(src):
        import subprocess
        cmd = [rustc_bin(), "-O", "--edition", "2021", "-o", out, src]
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode != 0:
            msg = r.stderr.strip().splitlines()
            print("  [rust build failed] " + (msg[0] if msg else "rustc failed"), file=sys.stderr)
            return None
    if not os.access(out, os.X_OK):
        os.chmod(out, 0o755)
    return out


def command_for(lang, bid):
    if lang == "bx":
        return [os.path.abspath(BLOOMX_BIN), os.path.join(HERE, "bx", bid + ".bx")]
    if lang == "py":
        return ["python3", os.path.join(HERE, "py", bid + ".py")]
    if lang == "node":
        return ["node", os.path.join(HERE, "js", bid + ".js")]
    if lang == "bun":
        return ["bun", os.path.join(HERE, "js", bid + ".js")]
    if lang == "perl":
        return ["perl", os.path.join(HERE, "pl", bid + ".pl")]
    if lang == "c":
        b = c_binary(bid)
        return [b] if b else None
    if lang == "rust":
        b = rust_binary(bid)
        return [b] if b else None
    return None


LAUNCHER = None


def ensure_launcher():
    """Compile the tiny rusage_runner helper (keeps ru_maxrss honest)."""
    global LAUNCHER
    if LAUNCHER is not None:
        return LAUNCHER
    if tool("gcc") is None:
        LAUNCHER = ""
        return LAUNCHER
    os.makedirs(BUILD, exist_ok=True)
    src = os.path.join(HERE, "support", "rusage_runner.c")
    out = os.path.join(BUILD, "rusage_runner")
    if (not os.path.isfile(out)) or os.path.getmtime(out) < os.path.getmtime(src):
        import subprocess
        r = subprocess.run(["gcc", "-O2", "-o", out, src], capture_output=True, text=True)
        if r.returncode != 0:
            print("  [launcher build failed] " + r.stderr.strip()[:200], file=sys.stderr)
            LAUNCHER = ""
            return LAUNCHER
    if not os.access(out, os.X_OK):
        try:
            os.chmod(out, 0o755)
        except OSError:
            LAUNCHER = ""
            return LAUNCHER
    LAUNCHER = out
    return LAUNCHER


def run_once(cmd, timeout):
    """Run cmd; return (wall_s, maxrss_kb, exit_ok, stdout_text)."""
    exe = cmd[0] if os.path.sep in cmd[0] else (tool(cmd[0]) or cmd[0])
    fd, outpath = tempfile.mkstemp(prefix="bxbench_", suffix=".out")
    os.close(fd)
    fd2, errpath = tempfile.mkstemp(prefix="bxbench_", suffix=".err")
    os.close(fd2)
    try:
        launcher = ensure_launcher()
        if launcher:
            argv = [launcher, str(timeout), exe] + list(cmd[1:])
        else:
            argv = [exe] + list(cmd[1:])
        actions = [
            (os.POSIX_SPAWN_OPEN, 1, outpath, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o644),
            (os.POSIX_SPAWN_OPEN, 2, errpath, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o644),
        ]
        t0 = time.perf_counter()
        pid = os.posix_spawn(argv[0], argv, os.environ, file_actions=actions)
        deadline = time.monotonic() + timeout + 10
        while True:
            wpid, status, ru = os.wait4(pid, os.WNOHANG)
            if wpid == pid:
                break
            if time.monotonic() > deadline:
                os.kill(pid, 9)
                os.wait4(pid, 0)
                return (float("nan"), 0, False, "TIMEOUT")
            time.sleep(0.002)
        t1 = time.perf_counter()
        ok = os.WIFEXITED(status) and os.WEXITSTATUS(status) == 0
        with open(outpath, "r", errors="replace") as f:
            out = f.read().strip()
        with open(errpath, "r", errors="replace") as f:
            err = f.read()
        rss = ru.ru_maxrss  # KiB on Linux
        m = None
        import re as _re
        for line in err.splitlines():
            mm = _re.match(r"RUSAGE (\d+) (\d+) (\d+)", line)
            if mm:
                m = mm
        if m:
            rss = int(m.group(1))
            ok = ok and int(m.group(3)) == 0
        if not ok:
            detail = err.strip().splitlines()
            detail = [l for l in detail if not l.startswith("RUSAGE ") and not l.startswith("exec failed")]
            msg = (" ".join(detail))[-160:] if detail else ""
            out = "FAILED: exit %d %s" % (os.WEXITSTATUS(status) if os.WIFEXITED(status) else -1, msg)
        return (t1 - t0, rss, ok, out)
    finally:
        for pth in (outpath, errpath):
            try:
                os.unlink(pth)
            except OSError:
                pass


def bench_one(lang, bid, reps, warmup, timeout):
    cmd = command_for(lang, bid)
    if not cmd:
        return None
    if warmup:
        run_once(cmd, timeout)
    times, rsss = [], []
    for _ in range(reps):
        dt, rss, ok, out = run_once(cmd, timeout)
        if not ok:
            return {"error": out, "time": None, "rss": None, "out": out}
        times.append(dt)
        rsss.append(rss)
    return {"time": statistics.median(times), "rss": max(rsss),
            "out": out, "times": times}


def bench_startup(lang, reps, timeout):
    """Startup: run the hello program and take the median of 15 runs."""
    if lang == "c":
        cmd = c_binary("00_hello")
        cmd = [cmd] if cmd else None
    elif lang == "bx":
        cmd = [os.path.abspath(BLOOMX_BIN), os.path.join(HERE, "bx", "00_hello.bx")]
    elif lang == "py":
        cmd = ["python3", os.path.join(HERE, "py", "00_hello.py")]
    elif lang in ("node", "bun"):
        cmd = [lang, os.path.join(HERE, "js", "00_hello.js")]
    elif lang == "perl":
        cmd = ["perl", os.path.join(HERE, "pl", "00_hello.pl")]
    elif lang == "rust":
        b = rust_binary("00_hello")
        cmd = [b] if b else None
    else:
        cmd = None
    if not cmd:
        return None
    times, rsss = [], []
    n = max(15, reps)
    for _ in range(n):
        dt, rss, ok, out = run_once(cmd, timeout)
        if not ok:
            return {"error": out, "time": None, "rss": None, "out": out}
        times.append(dt)
        rsss.append(rss)
    return {"time": statistics.median(times), "rss": max(rsss), "out": out,
            "times": times}


def fmt_t(v):
    if v is None:
        return "—"
    if v < 0.001:
        return "%.2f ms" % (v * 1000)
    if v < 10:
        return "%.3f s" % v
    return "%.1f s" % v


def main():
    global BLOOMX_BIN
    ap = argparse.ArgumentParser()
    ap.add_argument("--only", default="", help="comma separated benchmark ids")
    ap.add_argument("--langs", default="", help="comma separated languages")
    ap.add_argument("--reps", type=int, default=3)
    ap.add_argument("--no-warmup", action="store_true")
    ap.add_argument("--timeout", type=float, default=300.0)
    ap.add_argument("--bloomx", default=BLOOMX_BIN)
    ap.add_argument("--save", default="", help="directory for RESULTS.md + results.json")
    ap.add_argument("--tag", default="", help="label stored in the JSON (e.g. 'before')")
    args = ap.parse_args()
    BLOOMX_BIN = args.bloomx

    only = set(x for x in args.only.split(",") if x)
    langs = [l for l in (args.langs.split(",") if args.langs else LANGS) if l]
    langs = [l for l in langs if have_lang(l)]
    missing = [l for l in LANGS if l not in langs]
    if missing:
        print("skipped (not installed): " + ", ".join(missing), file=sys.stderr)

    results = {}
    problems = []
    print("benchmark       " + "".join("%11s" % LABEL.get(l, l) for l in langs))
    print("-" * (16 + 11 * len(langs)))
    for bid, title in BENCHMARKS:
        if only and bid not in only:
            continue
        row = {}
        ref = None
        for lang in langs:
            if bid == "00_startup":
                r = bench_startup(lang, args.reps, args.timeout)
            else:
                r = bench_one(lang, bid, args.reps, not args.no_warmup, args.timeout)
            row[lang] = r
            if r is None:
                continue
            if r.get("error"):
                problems.append("%s/%s: %s" % (bid, lang, r["error"][:160]))
            elif ref is None:
                ref = r["out"]
            elif r["out"] != ref:
                problems.append("%s/%s: checksum %r != reference %r" %
                                (bid, lang, r["out"][:60], ref[:60]))
        results[bid] = {"title": title, "langs": row}
        cells = []
        for lang in langs:
            r = row.get(lang)
            if r is None:
                cells.append("%11s" % "—")
            elif r.get("error"):
                cells.append("%11s" % "FAIL")
            else:
                cells.append("%11s" % fmt_t(r["time"]))
        print("%-15s " % bid + "".join(cells))

    if problems:
        print("\nPROBLEMS:")
        for p in problems:
            print("  " + p)

    # markdown summary
    lines = []
    lines.append("# BloomX full-scale benchmark results" + ((" — " + args.tag) if args.tag else ""))
    lines.append("")
    lines.append("Wall-clock time, median of %d runs (plus one discarded warmup; startup = median of 15). "
                 "Peak RSS in MB is the maximum over runs." % args.reps)
    lines.append("")
    lines.append("| benchmark | " + " | ".join(LABEL.get(l, l) for l in langs) + " |")
    lines.append("|---|" + "---|" * len(langs))
    for bid, title in BENCHMARKS:
        if bid not in results:
            continue
        cells = []
        for lang in langs:
            r = results[bid]["langs"].get(lang)
            if r is None:
                cells.append("—")
            elif r.get("error"):
                cells.append("FAILED")
            else:
                cells.append(fmt_t(r["time"]))
        lines.append("| `%s` %s | %s |" % (bid, results[bid]["title"], " | ".join(cells)))
    lines.append("")
    lines.append("## Peak memory (MB)")
    lines.append("")
    lines.append("| benchmark | " + " | ".join(LABEL.get(l, l) for l in langs) + " |")
    lines.append("|---|" + "---|" * len(langs))
    for bid, title in BENCHMARKS:
        if bid not in results:
            continue
        cells = []
        for lang in langs:
            r = results[bid]["langs"].get(lang)
            if r is None:
                cells.append("—")
            elif r.get("error"):
                cells.append("FAILED")
            else:
                cells.append("%.1f" % (r["rss"] / 1024.0))
        lines.append("| `%s` | %s |" % (bid, " | ".join(cells)))
    lines.append("")
    md = "\n".join(lines)
    print()
    print(md)
    if args.save:
        os.makedirs(args.save, exist_ok=True)
        suffix = ("_" + args.tag) if args.tag else ""
        with open(os.path.join(args.save, "results%s.json" % suffix), "w") as f:
            json.dump({"tag": args.tag, "reps": args.reps, "langs": langs,
                       "results": results}, f, indent=1)
        with open(os.path.join(args.save, "RESULTS%s.md" % suffix), "w") as f:
            f.write(md + "\n")
        print("\nsaved to %s" % args.save)
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
