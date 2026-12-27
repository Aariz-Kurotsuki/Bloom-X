import os, statistics, subprocess, sys, time
BX = "/home/ubuntu/project/bloomx-src/Bloom-X/bloomx/bloomx"
ENV = dict(os.environ, BLOOMX_STDLIB="/home/ubuntu/project/bloomx-src/Bloom-X/bloomx/stdlib")
# name, bloomx args, nirqoba args, expected stdout first line
CASES = [
    ("fib(35)",        [BX, "/tmp/bench/fib.bx"],                    ["/tmp/bench/fib_cmp"],                    "9227465"),
    ("mix(200M)",      [BX, "/tmp/bench/mix.bx", "200000000"],       ["/tmp/bench/mix_cmp", "200000000"],       "357442497"),
    ("sum(500M)*",     [BX, "/tmp/bench/sum2.bx", "500000000"],      ["/tmp/bench/sum2_cmp", "500000000"],      "124999999750000000"),
    ("strcat(40k)",    [BX, "/tmp/bench/strcat.bx"],                 ["/tmp/bench/strcat_cmp"],                 "80000"),
    ("flt(100M)",      [BX, "/tmp/bench/flt.bx"],                    ["/tmp/bench/flt_cmp"],                    "18997896"),
    ("list(1M)",       [BX, "/tmp/bench/list.bx"],                   ["/tmp/bench/list_cmp"],                   "499999500000"),
    ("map(200k)",      [BX, "/tmp/bench/map.bx"],                    ["/tmp/bench/map_cmp"],                    "19999900000"),
    ("multi(20M)",     [BX, "/tmp/bench/multi_main.bx"],             ["/tmp/bench/multi_cmp"],                  "754146315"),
    ("ffi(10M)",       [BX, "/tmp/bench/ffi_main.bx"],               ["/tmp/bench/ffi_cmp"],                    "791121177"),
]
N = 7
def run_once(cmd):
    t0 = time.perf_counter()
    p = subprocess.run(cmd, env=ENV, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    dt = time.perf_counter() - t0
    return dt, p.returncode, p.stdout.strip()
print(f"runs per case: {N} (median of wall-clock seconds, output checked every run)")
for name, bx, nrq, want in CASES:
    res = {}
    for label, cmd in (("bx", bx), ("nrq", nrq)):
        times = []
        for i in range(N):
            dt, rc, out = run_once(cmd)
            if rc != 0 or out.splitlines()[:1] != [want]:
                print(f"MISMATCH {name} {label} rc={rc} out={out!r} want={want!r}"); sys.exit(1)
            times.append(dt)
        res[label] = (statistics.median(times), min(times), max(times))
    bm, bmin, bmax = res["bx"]; nm, nmin, nmax = res["nrq"]
    speed = bm / nm
    print(f"{name:14s} bloomx {bm:7.3f}s (min {bmin:.3f})   nirqoba {nm:7.3f}s (min {nmin:.3f})   nirqoba/bloomx {speed:5.2f}x")
# Nirqoba build time (AOT compile only), median of 3
bt = []
for i in range(3):
    t0 = time.perf_counter()
    p = subprocess.run(["/tmp/nrq", "build", "-O2", "/tmp/bench/fib.nrqba", "-o", "/tmp/bench/_fib_build_probe"],
                       cwd="/tmp/nirqoba-deb/root/opt/nirqoba", env=dict(os.environ, PATH="/tmp/bench/shim:" + os.environ["PATH"]),
                       stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    bt.append(time.perf_counter() - t0)
    if p.returncode != 0: print("build failed", p.stderr.decode()[:200]); sys.exit(1)
print(f"nirqoba build -O2 fib.nrqba: median {statistics.median(bt):.3f}s (min {min(bt):.3f}s); bloomx has no separate build step (fib(35) run above compiles+JITs then runs)")
