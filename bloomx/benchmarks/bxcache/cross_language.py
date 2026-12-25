#!/usr/bin/env python3
"""bxcache/cross_language.py — cache benchmark vs Python, Node, Bun and C.

Usage: python3 benchmarks/bxcache/cross_language.py [--bin ./bloomx] [--reps 5]

Measures whole-process wall time (median) on workloads that are front-end
heavy or startup-heavy, where the compiled-program cache (.bxc) matters:

  hello        tiny script (process startup floor)
  funcs_150    150 generated functions + trivial main (parse-heavy)
  flat_3000    3000 flat `acc = acc + 1` statements (long flat program)
  module_150   150 functions in an imported module; main calls one
               (exercises module caching: BloomX .bxc, Python __pycache__,
               Node NODE_COMPILE_CACHE)
  realistic    benchmarks/bxcache/realistic.{bx,py,js,c}: a 20-function
               utility script with branches/loops and a short driver

Engines and modes:
  BloomX       no-cache | cold (empty cache: parse + save) | hit (warm .bxc)
  Python       fresh (no __pycache__) | warm (reuse dir; __pycache__ for imports)
  Node         fresh | NODE_COMPILE_CACHE warm
  Bun          plain
  C (-O2)      compiled binary run time (gcc compile time reported separately)

All engines must print identical output; BloomX hits are verified with
BLOOMX_CACHE_DEBUG=1.
"""
import argparse
import os
import platform
import shutil
import statistics
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))  # bloomx/


# ─── source generators ───────────────────────────────────────────────────────

def gen_funcs_bx(n):
    parts = ["func fn%d(x: int) -> int: [ <~ x * %d + %d ]\n"
             % (i, (i % 7) + 2, i) for i in range(n)]
    parts.append("write(fn%d(10))\n" % (n - 1))
    return "".join(parts)


def gen_funcs_py(n):
    parts = ["def fn%d(x):\n    return x * %d + %d\n"
             % (i, (i % 7) + 2, i) for i in range(n)]
    parts.append("print(fn%d(10))\n" % (n - 1))
    return "".join(parts)


def gen_funcs_js(n):
    parts = ["function fn%d(x) { return x * %d + %d; }\n"
             % (i, (i % 7) + 2, i) for i in range(n)]
    parts.append("console.log(fn%d(10));\n" % (n - 1))
    return "".join(parts)


def gen_funcs_c(n):
    parts = ["#include <stdio.h>\n"]
    for i in range(n):
        parts.append("long long fn%d(long long x) { return x * %d + %d; }\n"
                     % (i, (i % 7) + 2, i))
    parts.append("int main(void) { printf(\"%%lld\\n\", fn%d(10)); return 0; }\n"
                 % (n - 1))
    return "".join(parts)


def gen_flat_bx(n):
    return "letx acc: 0\n" + "acc = acc + 1\n" * n + "write(acc)\n"


def gen_flat_py(n):
    return "acc = 0\n" + "acc = acc + 1\n" * n + "print(acc)\n"


def gen_flat_js(n):
    return "let acc = 0;\n" + "acc = acc + 1;\n" * n + "console.log(acc);\n"


def gen_flat_c(n):
    return ("#include <stdio.h>\nint main(void) {\n    long long acc = 0;\n"
            + "    acc = acc + 1;\n" * n + "    printf(\"%lld\\n\", acc);\n"
            "    return 0;\n}\n")


def module_sources(n):
    """Files for the module workload across engines (C not applicable)."""
    funcs_bx = "".join("func fn%d(x: int) -> int: [ <~ x * %d + %d ]\n"
                       % (i, (i % 7) + 2, i) for i in range(n))
    funcs_py = "".join("def fn%d(x):\n    return x * %d + %d\n"
                       % (i, (i % 7) + 2, i) for i in range(n))
    funcs_js = "".join("function fn%d(x) { return x * %d + %d; }\n"
                       % (i, (i % 7) + 2, i) for i in range(n))
    return {
        "helper.bx": funcs_bx,
        "main.bx": "resonate \"helper.bx\" as m\nwrite(m.fn%d(10))\n" % (n - 1),
        "helper.py": funcs_py,
        "main.py": "from helper import fn%d\nprint(fn%d(10))\n" % (n - 1, n - 1),
        "helper.js": funcs_js + "module.exports = { fn%d };\n" % (n - 1),
        "main.js": "const { fn%d } = require(\"./helper.js\");\n"
                   "console.log(fn%d(10));\n" % (n - 1, n - 1),
    }


def read_text(path):
    with open(path) as f:
        return f.read()


# ─── timing helpers ──────────────────────────────────────────────────────────

def clean_env(extra=None):
    env = dict(os.environ)
    for k in ("BLOOMX_CACHE_DIR", "BLOOMX_NO_CACHE", "BLOOMX_CACHE_DEBUG",
              "NODE_COMPILE_CACHE", "PYTHONDONTWRITEBYTECODE",
              "PYTHONPYCACHEPREFIX"):
        env.pop(k, None)
    env["NO_COLOR"] = "1"
    if extra:
        env.update(extra)
    return env


def run_timed(cmd, cwd, env_extra=None, check=True):
    env = clean_env(env_extra)
    t0 = time.perf_counter()
    p = subprocess.run(cmd, cwd=cwd, env=env, stdout=subprocess.PIPE,
                       stderr=subprocess.PIPE, timeout=120)
    dt = time.perf_counter() - t0
    out = p.stdout.decode("utf-8", "replace")
    if check and p.returncode != 0:
        raise RuntimeError("command failed: %s\n%s" %
                           (" ".join(cmd), p.stderr.decode("utf-8", "replace")))
    return dt, out


def median_ms(times):
    return statistics.median(times) * 1000.0


class Workdir:
    """A source directory plus disposable per-rep copy dirs."""

    def __init__(self, root, name, files):
        self.root = os.path.join(root, name)
        self.src = os.path.join(self.root, "src")
        os.makedirs(self.src)
        for fn, content in files.items():
            with open(os.path.join(self.src, fn), "w") as f:
                f.write(content)
        self.n = 0

    def fresh(self):
        self.n += 1
        d = os.path.join(self.root, "run%d" % self.n)
        shutil.rmtree(d, ignore_errors=True)
        shutil.copytree(self.src, d)
        return d

    def persistent(self, tag):
        d = os.path.join(self.root, tag)
        shutil.rmtree(d, ignore_errors=True)
        shutil.copytree(self.src, d)
        return d


def bench_workload(root, name, files, ref_engine, engines, reps, binp,
                   bx_main, py_main, js_main, c_name, bx_hits):
    """Run all applicable engines/modes; return dict of median ms (or None)."""
    wd = Workdir(root, name, files)
    res = {}
    outputs = {}

    def record_output(key, out):
        outputs[key] = out.rstrip("\r\n")

    # ── BloomX ──────────────────────────────────────────────────────────────
    if "bx" in engines:
        main_bx = os.path.join(wd.src, bx_main)
        nocache_dir = os.path.join(wd.root, "bx_nocache_unused")
        os.makedirs(nocache_dir, exist_ok=True)
        times = []
        for _ in range(reps):
            dt, out = run_timed([binp, "--no-cache", main_bx], cwd=wd.src,
                                env_extra={"BLOOMX_CACHE_DIR": nocache_dir})
            times.append(dt)
        res["bx_nocache"] = median_ms(times)
        record_output("bx_nocache", out)

        # cold: fresh cache dir every rep
        times = []
        cold_dir = os.path.join(wd.root, "bx_cache_cold")
        for _ in range(reps):
            shutil.rmtree(cold_dir, ignore_errors=True)
            os.makedirs(cold_dir)
            dt, out = run_timed([binp, main_bx], cwd=wd.src,
                                env_extra={"BLOOMX_CACHE_DIR": cold_dir})
            times.append(dt)
        res["bx_cold"] = median_ms(times)
        record_output("bx_cold", out)
        shutil.rmtree(cold_dir, ignore_errors=True)

        # hit: persistent warm cache dir, primed once, verified via debug
        warm_dir = os.path.join(wd.root, "bx_cache_warm")
        shutil.rmtree(warm_dir, ignore_errors=True)
        os.makedirs(warm_dir)
        run_timed([binp, main_bx], cwd=wd.src,
                  env_extra={"BLOOMX_CACHE_DIR": warm_dir})
        p = subprocess.run([binp, main_bx], cwd=wd.src,
                           env=clean_env({"BLOOMX_CACHE_DIR": warm_dir,
                                          "BLOOMX_CACHE_DEBUG": "1"}),
                           stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        dbg_lines = [l for l in p.stderr.decode("utf-8", "replace").splitlines()
                     if l.startswith("bxcache:")]
        hits = sum(1 for l in dbg_lines if l.startswith("bxcache: hit"))
        misses = [l for l in dbg_lines if l.startswith("bxcache: miss")]
        if hits != bx_hits:
            raise RuntimeError("%s: expected %d bx cache hits, got %d (%r)"
                               % (name, bx_hits, hits, dbg_lines))
        if misses:
            raise RuntimeError("%s: unexpected misses in warm run: %r"
                               % (name, misses))
        times = []
        for _ in range(reps):
            dt, out = run_timed([binp, main_bx], cwd=wd.src,
                                env_extra={"BLOOMX_CACHE_DIR": warm_dir})
            times.append(dt)
        res["bx_hit"] = median_ms(times)
        record_output("bx_hit", out)
        res["_bx_cache_bytes"] = sum(
            os.path.getsize(os.path.join(warm_dir, f))
            for f in os.listdir(warm_dir) if f.endswith(".bxc"))
        res["_bx_cache_files"] = sum(
            1 for f in os.listdir(warm_dir) if f.endswith(".bxc"))

    # ── Python ──────────────────────────────────────────────────────────────
    if "py" in engines and py_main:
        # fresh: no __pycache__ (fresh copy per rep)
        times = []
        for _ in range(reps):
            d = wd.fresh()
            dt, out = run_timed(["python3", py_main], cwd=d)
            times.append(dt)
            shutil.rmtree(d, ignore_errors=True)
        res["py_fresh"] = median_ms(times)
        record_output("py_fresh", out)

        # warm: persistent dir; prime once (creates __pycache__ on import)
        d = wd.persistent("py_warm")
        run_timed(["python3", py_main], cwd=d)
        times = []
        for _ in range(reps):
            dt, out = run_timed(["python3", py_main], cwd=d)
            times.append(dt)
        res["py_warm"] = median_ms(times)
        record_output("py_warm", out)
        if os.path.isdir(os.path.join(d, "__pycache__")):
            res["_py_pyc"] = sum(
                os.path.getsize(os.path.join(d, "__pycache__", f))
                for f in os.listdir(os.path.join(d, "__pycache__")))

    # ── Node ────────────────────────────────────────────────────────────────
    if "node" in engines and js_main:
        times = []
        for _ in range(reps):
            d = wd.fresh()
            dt, out = run_timed(["node", js_main], cwd=d)
            times.append(dt)
            shutil.rmtree(d, ignore_errors=True)
        res["node_fresh"] = median_ms(times)
        record_output("node_fresh", out)

        d = wd.persistent("node_warm")
        cdir = os.path.join(wd.root, "node_compile_cache")
        shutil.rmtree(cdir, ignore_errors=True)
        os.makedirs(cdir)
        run_timed(["node", js_main], cwd=d, env_extra={"NODE_COMPILE_CACHE": cdir})
        times = []
        for _ in range(reps):
            dt, out = run_timed(["node", js_main], cwd=d,
                                env_extra={"NODE_COMPILE_CACHE": cdir})
            times.append(dt)
        res["node_cache"] = median_ms(times)
        record_output("node_cache", out)

    # ── Bun ─────────────────────────────────────────────────────────────────
    if "bun" in engines and js_main:
        d = wd.persistent("bun_run")
        # prime once, then time
        run_timed(["bun", js_main], cwd=d)
        times = []
        for _ in range(reps):
            dt, out = run_timed(["bun", js_main], cwd=d)
            times.append(dt)
        res["bun"] = median_ms(times)
        record_output("bun", out)

    # ── C ───────────────────────────────────────────────────────────────────
    if "c" in engines and c_name:
        d = wd.persistent("c_run")
        bin_path = os.path.join(wd.root, "c_prog")
        t0 = time.perf_counter()
        cp = subprocess.run(["gcc", "-O2", "-std=c99", "-o", bin_path,
                             os.path.join(wd.src, c_name)],
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        res["_c_compile_ms"] = (time.perf_counter() - t0) * 1000.0
        if cp.returncode != 0:
            raise RuntimeError("gcc failed for %s: %s" %
                               (name, cp.stderr.decode("utf-8", "replace")))
        times = []
        for _ in range(reps):
            dt, out = run_timed([bin_path], cwd=d)
            times.append(dt)
        res["c_run"] = median_ms(times)
        record_output("c_run", out)

    # ── output equality check ───────────────────────────────────────────────
    if ref_engine in outputs:
        ref = outputs[ref_engine]
        for k, v in outputs.items():
            if v != ref:
                raise RuntimeError("%s: output mismatch %s=%r vs %s=%r" %
                                   (name, k, v, ref_engine, ref))
        res["_output"] = ref.replace("\n", " / ")
    return res


def fmt(v):
    return "n/a" if v is None else "%.2f" % v


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="./bloomx")
    ap.add_argument("--reps", type=int, default=5)
    ap.add_argument("--funcs-n", type=int, default=150)
    ap.add_argument("--flat-n", type=int, default=3000)
    ap.add_argument("--only", default=None,
                    help="comma list: hello,funcs,flat,module,realistic")
    args = ap.parse_args()

    binp = os.path.abspath(args.bin)
    engines = ["bx"]
    for e, tool in (("py", "python3"), ("node", "node"), ("bun", "bun"),
                    ("c", "gcc")):
        if shutil.which(tool):
            engines.append(e)

    only = set(args.only.split(",")) if args.only else None

    def want(key):
        return only is None or key in only

    workloads = []
    if want("hello"):
        workloads.append(dict(
            name="hello",
            files={"main.bx": 'write("hi")\n', "main.py": 'print("hi")\n',
                   "main.js": 'console.log("hi");\n',
                   "main.c": '#include <stdio.h>\nint main(void) { printf("hi\\n"); return 0; }\n'},
            ref="bx_nocache", bx_main="main.bx", py_main="main.py",
            js_main="main.js", c_name="main.c", bx_hits=1))
    if want("funcs"):
        n = args.funcs_n
        workloads.append(dict(
            name="funcs_%d" % n,
            files={"main.bx": gen_funcs_bx(n), "main.py": gen_funcs_py(n),
                   "main.js": gen_funcs_js(n), "main.c": gen_funcs_c(n)},
            ref="bx_nocache", bx_main="main.bx", py_main="main.py",
            js_main="main.js", c_name="main.c", bx_hits=1))
    if want("flat"):
        n = args.flat_n
        workloads.append(dict(
            name="flat_%d" % n,
            files={"main.bx": gen_flat_bx(n), "main.py": gen_flat_py(n),
                   "main.js": gen_flat_js(n), "main.c": gen_flat_c(n)},
            ref="bx_nocache", bx_main="main.bx", py_main="main.py",
            js_main="main.js", c_name="main.c", bx_hits=1))
    if want("module"):
        files = module_sources(args.funcs_n)
        workloads.append(dict(
            name="module_%d" % args.funcs_n, files=files,
            ref="bx_nocache", bx_main="main.bx", py_main="main.py",
            js_main="main.js", c_name=None, bx_hits=2))
    if want("realistic"):
        files = {
            "main.bx": read_text(os.path.join(HERE, "realistic.bx")),
            "main.py": read_text(os.path.join(HERE, "realistic.py")),
            "main.js": read_text(os.path.join(HERE, "realistic.js")),
            "main.c": read_text(os.path.join(HERE, "realistic.c")),
        }
        workloads.append(dict(
            name="realistic", files=files, ref="bx_nocache",
            bx_main="main.bx", py_main="main.py", js_main="main.js",
            c_name="main.c", bx_hits=1))

    root = tempfile.mkdtemp(prefix="bxc_cross_")
    rows = []
    try:
        for w in workloads:
            r = bench_workload(root, w["name"], w["files"], w["ref"], engines,
                               args.reps, binp, w["bx_main"], w["py_main"],
                               w["js_main"], w["c_name"], w["bx_hits"])
            r["name"] = w["name"]
            rows.append(r)
    finally:
        shutil.rmtree(root, ignore_errors=True)

    print("### bxcache cross-language benchmark")
    print()
    print("Host: %s %s | Python %s | Node %s | Bun %s | gcc (Debian) | "
          "median of %d full-process runs, wall ms" %
          (platform.system(), platform.machine(), platform.python_version(),
           node_version(), bun_version(), args.reps))
    print()
    print("| workload | BloomX no-cache | BloomX cold (miss) | BloomX hit | "
          "Python fresh | Python warm | Node fresh | Node compile cache | Bun | C -O2 run |")
    print("|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|")
    for r in rows:
        print("| %s | %s | %s | %s | %s | %s | %s | %s | %s | %s |" % (
            r["name"], fmt(r.get("bx_nocache")), fmt(r.get("bx_cold")),
            fmt(r.get("bx_hit")), fmt(r.get("py_fresh")), fmt(r.get("py_warm")),
            fmt(r.get("node_fresh")), fmt(r.get("node_cache")),
            fmt(r.get("bun")), fmt(r.get("c_run"))))
    print()
    print("BloomX outputs / cache entries:")
    for r in rows:
        print("- `%s`: output `%s`; %d .bxc file(s), %d bytes; bx cache speedup "
              "%.2fx vs no-cache" %
              (r["name"], r.get("_output", "?"), r.get("_bx_cache_files", 0),
               r.get("_bx_cache_bytes", 0),
               (r["bx_nocache"] / r["bx_hit"]) if r.get("bx_hit") else 0))
    print()
    print("C compile times (one-off, not included in C run column):")
    for r in rows:
        if "_c_compile_ms" in r:
            print("- `%s`: %.0f ms" % (r["name"], r["_c_compile_ms"]))
    print()
    print("Notes: 'cold' includes writing the .bxc entry; 'hit' still recompiles")
    print("the cached AST to bytecode/JIT runners.  Python does not cache a")
    print("directly executed main script (only imported modules get .pyc), so")
    print("Python fresh = warm except for `module_*`.  Node's NODE_COMPILE_CACHE")
    print("only caches required modules as well.")
    return 0


def node_version():
    p = shutil.which("node")
    if not p:
        return "n/a"
    r = subprocess.run([p, "--version"], capture_output=True, text=True)
    return r.stdout.strip() or "n/a"


def bun_version():
    p = shutil.which("bun")
    if not p:
        return "n/a"
    r = subprocess.run([p, "--version"], capture_output=True, text=True)
    return r.stdout.strip() or "n/a"


if __name__ == "__main__":
    sys.exit(main())
