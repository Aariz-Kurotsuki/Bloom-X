#!/usr/bin/env bash
# tools/ffi3bench/run.sh — Gate 3a-2 / 3b / 3c benchmark + visual report.
# Measures in-pointer list copy, by-value/in/out structs and callback
# invocation in BloomX against direct C calls and Python ctypes (same C
# helper library), verifies checksums agree, and renders a self-contained
# HTML report with inline SVG charts.
#
# Environment: BLOOMX_BIN, BENCH_N (default 200000), REPS (default 5),
#              OUT_HTML (docs/archive/ffi/FFI_GATE3_BENCH_REPORT.html),
#              OUT_JSON (docs/archive/ffi/ffi_gate3_bench_results.json)
set -u
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
BIN="${BLOOMX_BIN:-$ROOT/bloomx}"
N="${BENCH_N:-200000}"
REPS="${REPS:-5}"
OUT_HTML="${OUT_HTML:-$ROOT/../docs/archive/ffi/FFI_GATE3_BENCH_REPORT.html}"
OUT_JSON="${OUT_JSON:-$ROOT/../docs/archive/ffi/ffi_gate3_bench_results.json}"

[ -x "$BIN" ] || { echo "bloomx binary not found at $BIN (run make first)" >&2; exit 1; }
WORK="$(mktemp -d "${TMPDIR:-/tmp}/bx_g3bench.XXXXXX")"
trap 'rm -rf "$WORK"' EXIT

gcc -shared -fPIC -O2 -o "$WORK/g3benchlib.so" "$HERE/g3benchlib.c" || exit 1
gcc -O2 -ffp-contract=off -o "$WORK/bench_g3_c" "$HERE/bench_g3_c.c" "$HERE/g3benchlib.c" || exit 1
cp "$HERE/bench_g3.bx" "$HERE/bench_g3.py" "$WORK/"

python3 - "$BIN" "$WORK" "$N" "$REPS" "$OUT_JSON" "$OUT_HTML" "$HERE" <<'PY'
import datetime, json, os, platform, socket, subprocess, sys
BIN, WORK, N, REPS, OUT_JSON, OUT_HTML, HERE = sys.argv[1:8]
N = int(N); REPS = int(REPS)
WORKLOADS = [
    ("in_list", "in-list copy-in", "`in int32` — BloomX list [1,2,3,4] copied to a private C array, length passed separately, summed."),
    ("struct_in", "in struct (16 B)", "`struct Point { int32 x; double y; }` passed as `in Point` const pointer to a private copy; norm squared."),
    ("struct_value", "struct by value", "`Point add_point(Point, Point)` — mixed INTEGER/SSE eightbytes in registers, struct returned in rax + xmm0."),
    ("struct_out", "out struct", "`fill_point(&o)` — zeroed private buffer, C writes, fresh BloomX map returned and `o` replaced."),
    ("callback", "callback", "`apply_bin(10, 20, add)` — C invokes a BloomX function through a W^X trampoline; result returned to C."),
]
def run(cmd, cwd):
    p = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, timeout=300)
    if p.returncode != 0:
        raise RuntimeError("command failed: %s\n%s\n%s" % (" ".join(cmd), p.stdout, p.stderr))
    line = p.stdout.strip().splitlines()[-1].split()
    return line[3], line[4]  # seconds, checksum
rows = []
for wid, name, desc in WORKLOADS:
    res = {}
    for driver in ("c", "bloomx", "python"):
        best = None; chk = None
        for _ in range(REPS):
            if driver == "c":
                sec, c = run(["./bench_g3_c", wid, str(N)], WORK)
            elif driver == "bloomx":
                sec, c = run([BIN, "bench_g3.bx", wid, str(N)], WORK)
            else:
                sec, c = run(["python3", "bench_g3.py", wid, str(N)], WORK)
            sec = float(sec)
            if best is None or sec < best:
                best = sec; chk = c
        def same(a, b):
            try: return abs(float(a) - float(b)) < 1e-3
            except ValueError: return a == b
        res[driver] = {"sec": best, "ns": best / N * 1e9, "checksum": chk}
    ok = (same(res["c"]["checksum"], res["bloomx"]["checksum"]) and
          same(res["c"]["checksum"], res["python"]["checksum"]))
    rows.append({"id": wid, "name": name, "desc": desc, "results": res,
                 "checksum_ok": ok})
    print("  %-14s C %8.2f ns  BloomX %8.2f ns  Python %8.2f ns  checksum=%s" % (
        wid, res["c"]["ns"], res["bloomx"]["ns"], res["python"]["ns"],
        "OK" if ok else "MISMATCH"))
if not all(r["checksum_ok"] for r in rows):
    sys.exit("checksum mismatch between drivers")
def sh(cmd):
    try: return subprocess.run(cmd, capture_output=True, text=True).stdout.strip()
    except Exception: return ""
cpu = ""
for line in open("/proc/cpuinfo", encoding="utf-8", errors="replace"):
    if line.startswith("model name"):
        cpu = line.split(":", 1)[1].strip(); break
meta = {
    "date": datetime.datetime.now().strftime("%Y-%m-%d %H:%M"),
    "cpu": cpu or platform.processor() or "unknown CPU",
    "cores": os.cpu_count(),
    "host": socket.gethostname(),
    "gcc": (sh(["gcc", "--version"]).splitlines() or ["gcc"])[0],
    "bloomx": BIN,
    "n": N, "reps": REPS,
    "unit": "ns per call (best of %d runs, same N per driver)" % REPS,
    "engine": "Gate 3a-2/3b/3c signatures are VM-only (native JIT declines them); C is direct-call lower bound; Python 3 ctypes drives the same .so.",
    "checksums": "All three drivers produce identical checksums for every workload.",
}
data = {"meta": meta, "rows": rows}
os.makedirs(os.path.dirname(OUT_JSON), exist_ok=True)
with open(OUT_JSON, "w") as f:
    json.dump(data, f, indent=2)
subprocess.run([sys.executable, os.path.join(HERE, "report.py"),
                "--json", OUT_JSON, "--html", OUT_HTML], check=True)
print("Wrote", OUT_JSON)
print("Wrote", OUT_HTML)
PY
