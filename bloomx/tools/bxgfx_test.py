#!/usr/bin/env python3
"""SDL2 graphics shim tests (libbxgfx.so over the Gate 3a FFI).

Exercises the shim through BloomX declarations only: flat create/draw/fill/
clear/present/poll/get_pixel/inject/destroy, out-parameter event flattening,
`consumes` handle retirement, pre-call faults, pixel clipping, two-window
isolation, JIT/SJIT decline, .bxc cache parity, help(), the shipped demo
example, and a VM == JIT == JIT+SJIT == ASan/UBSan differential oracle
(leak detection is a hard gate).

Usage: bxgfx_test.py ./bloomx [vm_only_bloomx [asan_bloomx [shim_lib.so [shim_asan.so]]]]
"""
import os
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BIN = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else os.path.join(ROOT, "bloomx"))
VM_BIN = os.path.abspath(sys.argv[2]) if len(sys.argv) > 2 else None
ASAN_BIN = os.path.abspath(sys.argv[3]) if len(sys.argv) > 3 else None
SHIM_LIB = os.path.abspath(sys.argv[4]) if len(sys.argv) > 4 else os.path.join(ROOT, "shim", "libbxgfx.so")
ASAN_LIB = os.path.abspath(sys.argv[5]) if len(sys.argv) > 5 else None

passes = 0
fails = 0


def check(cond, label, detail=""):
    global passes, fails
    if cond:
        passes += 1
        print("  PASS  " + label)
    else:
        fails += 1
        print("  FAIL  " + label + (("  -- " + detail) if detail else ""))


def base_env(extra=None):
    env = dict(os.environ)
    for k in ("BLOOMX_CACHE_DIR", "BLOOMX_NO_CACHE", "BLOOMX_CACHE_DEBUG",
              "BLOOMX_HISTORY_FILE", "BLOOMX_JIT_LOOP_STATS",
              "BLOOMX_JIT_FUNC_STATS", "BLOOMX_SJIT", "BLOOMX_SJIT_STATS",
              "ASAN_OPTIONS", "UBSAN_OPTIONS", "LD_PRELOAD"):
        env.pop(k, None)
    env["NO_COLOR"] = "1"
    env["SDL_VIDEODRIVER"] = "dummy"
    if extra:
        env.update(extra)
    return env


def write(path, text):
    with open(path, "w") as f:
        f.write(text)


def run_script(tmp, name, text, binpath=None, extra_env=None, timeout=60):
    path = os.path.join(tmp, name)
    write(path, text)
    p = subprocess.run([binpath or BIN, name], cwd=tmp,
                       env=base_env(extra_env), capture_output=True,
                       text=True, timeout=timeout)
    return p


def bridge_decl(lib):
    return (
        'foreign "' + lib + '": [\n'
        '  func create_window(w: int32, h: int32, title: str) -> handle\n'
        '  func draw_pixel(win: handle, x: int32, y: int32, color: int32) -> none\n'
        '  func fill_rect(win: handle, x: int32, y: int32, w: int32, h: int32, color: int32) -> none\n'
        '  func clear(win: handle, color: int32) -> none\n'
        '  func present(win: handle) -> none\n'
        '  func poll_event(win: handle, kind: out int32, a: out int32, b: out int32) -> int32\n'
        '  func destroy_window(win: handle consumes) -> none\n'
        '  func get_pixel(win: handle, x: int32, y: int32) -> int32\n'
        '  func inject_event(win: handle, kind: int32, a: int32, b: int32) -> int32\n'
        ']\n'
    )


CORE = (
    'letx win: create_window(64, 48, "core")\n'
    'assert(win != none)\n'
    'write("type=" + type(win) + ",print=" + str(win))\n'
    'clear(win, 1122867)\n'                       # 0x112233
    'write("clear=" + str(get_pixel(win, 0, 0)) + "," + str(get_pixel(win, 63, 47)))\n'
    'draw_pixel(win, 5, 6, 11189196)\n'           # 0xAABBCC
    'write("px=" + str(get_pixel(win, 5, 6)) + ",n=" + str(get_pixel(win, 6, 6)))\n'
    'draw_pixel(win, -1, 0, 16777215)\n'
    'draw_pixel(win, 64, 0, 16777215)\n'
    'write("oob=" + str(get_pixel(win, -1, 0)) + "," + str(get_pixel(win, 64, 0)))\n'
    'fill_rect(win, -2, -3, 10, 10, 16711680)\n'  # 0xFF0000 clipped
    'write("fill=" + str(get_pixel(win, 0, 0)) + "," + str(get_pixel(win, 7, 6))'
    ' + "," + str(get_pixel(win, 8, 6)) + "," + str(get_pixel(win, 7, 7)))\n'
    'present(win)\n'
    'letx k: 99\nletx a: 99\nletx b: 99\n'
    'write("empty=" + str(poll_event(win, &k, &a, &b)) + "," + str(k) + "," + str(a) + "," + str(b))\n'
    'write("inj=" + str(inject_event(win, 1, 32, 17)) + "," + str(inject_event(win, 7, 0, 0))'
    ' + "," + str(inject_event(win, 0, 0, 0)))\n'
    'write("poll=" + str(poll_event(win, &k, &a, &b)) + "," + str(k) + "," + str(a) + "," + str(b))\n'
    'write("poll2=" + str(poll_event(win, &k, &a, &b)) + "," + str(k) + "," + str(a))\n'
    'write("inj3=" + str(inject_event(win, 3, 12, 34)))\n'
    'write("poll3=" + str(poll_event(win, &k, &a, &b)) + "," + str(k) + "," + str(a) + "," + str(b))\n'
    'inject_event(win, 6, 0, 0)\n'
    'write("poll6=" + str(poll_event(win, &k, &a, &b)) + "," + str(k) + "," + str(a) + "," + str(b))\n'
    # none tolerated on handle parameters
    'write("none_px=" + str(get_pixel(none, 0, 0)))\n'
    'letx nk: 0\nletx na: 0\nletx nb: 0\n'
    'write("none_poll=" + str(poll_event(none, &nk, &na, &nb)) + "," + str(nk))\n'
    'write("none_inj=" + str(inject_event(none, 1, 0, 0)))\n'
    'draw_pixel(none, 0, 0, 0)\nfill_rect(none, 0, 0, 1, 1, 0)\nclear(none, 0)\npresent(none)\n'
    'write("none_ok")\n'
    # failed creates return none
    'write("bad=" + str(create_window(0, 10, "x") == none) + "," + str(create_window(9000, 10, "x") == none))\n'
    # second window has an isolated buffer
    'letx w2: create_window(32, 24, "two")\n'
    'assert(w2 != none)\n'
    'clear(w2, 65280)\n'                          # 0x00FF00
    'clear(win, 1)\n'
    'write("iso=" + str(get_pixel(w2, 0, 0)) + "," + str(get_pixel(win, 0, 0)))\n'
    'write("w2b=" + str(get_pixel(w2, 31, 23)) + "," + str(get_pixel(w2, 32, 0)))\n'
    'destroy_window(w2)\n'
    'write("survive=" + str(get_pixel(win, 0, 0)))\n'
    # pre-call faults are catchable and leave the window usable
    'letx s: "not-int"\n'
    'try: [ poll_event(win, &s, &a, &b) ] catch e: [ write("f1=" + e) ]\n'
    'try: [ poll_event(win, k, &a, &b) ] catch e: [ write("f2=" + e) ]\n'
    'letx z: 0\n'
    'try: [ clear(win, &z) ] catch e: [ write("f3=" + e) ]\n'
    'try: [ draw_pixel(5, 0, 0, 0) ] catch e: [ write("f4=" + e) ]\n'
    'try: [ destroy_window("x") ] catch e: [ write("f5=" + e) ]\n'
    'draw_pixel(win, 1, 1, 16711680)\n'
    'write("after_faults=" + str(get_pixel(win, 1, 1)))\n'
    # consumes retirement on both the destroyer and ordinary callers
    'destroy_window(win)\n'
    'write("destroy_none")\n'
    'try: [ draw_pixel(win, 0, 0, 16777215) ] catch e: [ write("retired1=" + e) ]\n'
    'try: [ destroy_window(win) ] catch e: [ write("retired2=" + e) ]\n'
    'destroy_window(none)\n'
    'write("done")\n'
)

CORE_WANT = "\n".join([
    "type=handle,print=handle",
    "clear=1122867,1122867",
    "px=11189196,n=1122867",
    "oob=-1,-1",
    "fill=16711680,16711680,1122867,1122867",
    "empty=0,0,0,0",
    "inj=1,0,0",
    "poll=1,1,32,17",
    "poll2=0,0,0",
    "inj3=1",
    "poll3=1,3,12,34",
    "poll6=1,6,0,0",
    "none_px=-1",
    "none_poll=0,0",
    "none_inj=0",
    "none_ok",
    "bad=true,true",
    "iso=65280,1",
    "w2b=65280,-1",
    "survive=1",
    "f1=foreign 'poll_event': argument 2 ('arg2') expects int32, got str",
    "f2=foreign 'poll_event': argument 2 ('arg2') is an out parameter and expects '&variable'",
    "f3=foreign 'clear': argument 2 ('arg2') is not an out parameter",
    "f4=foreign 'draw_pixel': argument 1 ('arg1') expects handle, got int",
    "f5=foreign 'destroy_window': argument 1 ('arg1') expects handle, got str",
    "after_faults=16711680",
    "destroy_none",
    "retired1=foreign 'draw_pixel': argument 1 ('arg1') handle is no longer valid (destroyed by 'destroy_window')",
    "retired2=foreign 'destroy_window': argument 1 ('arg1') handle is no longer valid (destroyed by 'destroy_window')",
    "done",
]) + "\n"


def main():
    tmp = tempfile.mkdtemp(prefix="bx_gfx_test_")

    # ── 1. the shipped demo example (relative bridge path from repo root) ──
    p = subprocess.run([BIN, "examples/06-ffi/gfx_demo.bx"], cwd=ROOT,
                       env=base_env(), capture_output=True, text=True, timeout=60)
    want_demo = "\n".join([
        "type:  handle",
        "corner= 1054752",
        "inside= 16755200",
        "rect= 43622",
        "oob= -1",
        "poll= 1  kind= 1  a= 27",
        "empty= 0  kind= 0",
        "caught:  foreign 'draw_pixel': argument 1 ('arg1') handle is no longer valid (destroyed by 'destroy_window')",
        "done",
    ]) + "\n"
    check(p.returncode == 0 and p.stdout == want_demo and p.stderr == "",
          "gfx_demo.bx runs end-to-end (relative shim path, dummy video)",
          repr(p.stdout) + " stderr=" + repr(p.stderr))

    # interactive example must at least parse/check
    p = subprocess.run([BIN, "--check", "examples/06-ffi/gfx_paint.bx"], cwd=ROOT,
                       env=base_env(), capture_output=True, text=True, timeout=60)
    check(p.returncode == 0, "gfx_paint.bx passes --check", p.stdout + p.stderr)

    p = subprocess.run([BIN, "--check", "examples/06-ffi/gfx_play.bx"], cwd=ROOT,
                       env=base_env(), capture_output=True, text=True, timeout=60)
    check(p.returncode == 0, "gfx_play.bx passes --check", p.stdout + p.stderr)

    p = subprocess.run([BIN, "--check", "examples/06-ffi/gfx_aurora.bx"], cwd=ROOT,
                       env=base_env(), capture_output=True, text=True, timeout=60)
    check(p.returncode == 0, "gfx_aurora.bx passes --check", p.stdout + p.stderr)

    # gfx_aurora headless snapshot: deterministic two-frame render through the
    # full nine-function shim + libm, synthetic events via inject_event, and a
    # P3 PPM exported by get_pixel read-back.  Exact pixels prove the read-back
    # and file export agree with the C framebuffer.
    ppm_path = os.path.join(tmp, "aurora.ppm")
    p = subprocess.run([BIN, "examples/06-ffi/gfx_aurora.bx",
                        "--save", ppm_path, "--t", "2.4"],
                       cwd=ROOT, env=base_env(), capture_output=True,
                       text=True, timeout=120)
    ppm_ok = False
    ppm_detail = "missing file"
    if os.path.exists(ppm_path):
        raw = open(ppm_path, "r").read().split()
        header_ok = raw[:4] == ["P3", "640", "400", "255"]
        px_ok = False
        if header_ok and len(raw) == 4 + 640 * 400 * 3:
            vals = list(map(int, raw[4:]))

            def px(x, y):
                i = (y * 640 + x) * 3
                return vals[i:i + 3]

            # (0, 0) is the untouched sky top; (536, 64) is the moon's centre.
            px_ok = (px(0, 0) == [4, 6, 22] and
                     px(536, 64) == [248, 240, 212])
        ppm_ok = header_ok and px_ok
        ppm_detail = "header_ok=%s px_ok=%s tokens=%d" % (header_ok, px_ok, len(raw))
    check(p.returncode == 0 and p.stderr == "" and
          "events= 3" in p.stdout and "injected= 3" in p.stdout and
          "clicks= 1" in p.stdout and "pixels= 256000" in p.stdout and ppm_ok,
          "gfx_aurora.bx headless snapshot: full shim + libm, injected events, PPM read-back",
          repr(p.stdout) + " stderr=" + repr(p.stderr) + " " + ppm_detail)

    # M3 quality knob: balanced/fast render coarser sky/water tiles and print
    # the effective grid; high above stays byte-identical in its checked pixels.
    qok = True
    qdetail = []
    for qname, grid in (("balanced", "80 x 50"), ("fast", "40 x 25")):
        qp = os.path.join(tmp, "aurora_%s.ppm" % qname)
        p = subprocess.run([BIN, "examples/06-ffi/gfx_aurora.bx",
                            "--quality", qname, "--save", qp, "--t", "2.4"],
                           cwd=ROOT, env=base_env(), capture_output=True,
                           text=True, timeout=120)
        if (p.returncode != 0 or p.stderr != "" or
                ("render grid:  " + grid) not in p.stdout or
                "quality:  " + qname not in p.stdout or
                "pixels= 256000" not in p.stdout or
                "events= 3" not in p.stdout or "clicks= 1" not in p.stdout or
                not os.path.exists(qp)):
            qok = False
            qdetail.append("%s rc=%s out=%r err=%r" % (qname, p.returncode, p.stdout, p.stderr))
            continue
        raw = open(qp, "r").read().split()
        if raw[:4] != ["P3", "640", "400", "255"] or len(raw) != 4 + 640 * 400 * 3:
            qok = False
            qdetail.append("%s bad ppm tokens=%d" % (qname, len(raw)))
    check(qok, "gfx_aurora.bx --quality balanced/fast: coarse tiles, effective grid, valid PPM",
          "; ".join(qdetail))

    p = subprocess.run([BIN, "examples/06-ffi/gfx_aurora.bx", "--quality", "ultra"],
                       cwd=ROOT, env=base_env(), capture_output=True, text=True, timeout=60)
    check(p.returncode == 2 and "unknown quality:  ultra" in p.stdout,
          "gfx_aurora.bx rejects an unknown --quality value",
          repr(p.stdout) + repr(p.stderr))

    p = subprocess.run([BIN, "examples/06-ffi/gfx_aurora.bx", "--quality"],
                       cwd=ROOT, env=base_env(), capture_output=True, text=True, timeout=60)
    check(p.returncode == 2 and "needs a value" in p.stdout,
          "gfx_aurora.bx --quality without a value exits cleanly",
          repr(p.stdout) + repr(p.stderr))

    # Fine tuning (--step): a custom tile step 1..20 with a ceil grid, and
    # --step wins over --quality in either flag order.
    sok = True
    sdetail = []
    cases = (
        (["--step", "3"], "step 3", "54 x 34", "12 x 12"),
        (["--step", "20"], "step 20", "8 x 5", "80 x 80"),
        (["--quality", "fast", "--step", "2"], "step 2", "80 x 50", "8 x 8"),
        (["--step", "2", "--quality", "fast"], "step 2", "80 x 50", "8 x 8"),
    )
    for flags, qlabel, grid, tile in cases:
        sp = os.path.join(tmp, "aurora_step.ppm")
        p = subprocess.run([BIN, "examples/06-ffi/gfx_aurora.bx"] + flags +
                           ["--save", sp, "--t", "2.4"],
                           cwd=ROOT, env=base_env(), capture_output=True,
                           text=True, timeout=120)
        if (p.returncode != 0 or p.stderr != "" or
                ("quality:  " + qlabel) not in p.stdout or
                ("render grid:  " + grid) not in p.stdout or
                ("tiles of  " + tile) not in p.stdout or
                "pixels= 256000" not in p.stdout or
                "events= 3" not in p.stdout or not os.path.exists(sp)):
            sok = False
            sdetail.append("%s rc=%s out=%r err=%r" % (flags, p.returncode, p.stdout, p.stderr))
            continue
        raw = open(sp, "r").read().split()
        if raw[:4] != ["P3", "640", "400", "255"] or len(raw) != 4 + 640 * 400 * 3:
            sok = False
            sdetail.append("%s bad ppm tokens=%d" % (flags, len(raw)))
    check(sok, "gfx_aurora.bx --step N: custom grid, overrides --quality, valid PPM",
          "; ".join(sdetail))

    sbad = True
    sbad_detail = []
    for flags, needle in ((["--step", "0"], "from 1 to 20"),
                          (["--step", "21"], "from 1 to 20"),
                          (["--step", "abc"], "from 1 to 20"),
                          (["--step"], "needs a value")):
        p = subprocess.run([BIN, "examples/06-ffi/gfx_aurora.bx"] + flags,
                           cwd=ROOT, env=base_env(), capture_output=True,
                           text=True, timeout=60)
        if p.returncode != 2 or needle not in p.stdout:
            sbad = False
            sbad_detail.append("%s rc=%s out=%r" % (flags, p.returncode, p.stdout))
    check(sbad, "gfx_aurora.bx rejects bad/missing --step values with exit 2",
          "; ".join(sbad_detail))

    # ── 2. core shim behaviour through BloomX (exact stdout) ───────────────
    decl_lib = bridge_decl(SHIM_LIB)
    p = run_script(tmp, "core.bx", decl_lib + CORE)
    check(p.returncode == 0 and p.stdout == CORE_WANT,
          "core shim script: pixels, clipping, events, faults, consumes",
          repr(p.stdout) + repr(p.stderr))

    # declaration-level rejection still applies to shim-shaped declarations
    p = run_script(tmp, "bad_decl.bx",
                   'foreign "' + SHIM_LIB + '": [\n'
                   '  func destroy_window(win: int32 consumes) -> none\n'
                   ']\n')
    check(p.returncode != 0 and "'consumes' is only valid on a 'handle' parameter" in (p.stdout + p.stderr),
          "consumes on a non-handle shim declaration is rejected", p.stdout + p.stderr)

    # pkg missing title type
    p = run_script(tmp, "bad_title.bx",
                   decl_lib + 'create_window(10, 10, none)\n')
    check(p.returncode != 0 and "expects str, got none" in (p.stdout + p.stderr),
          "create_window title none is a catchable type error", p.stdout + p.stderr)

    # ── 3. JIT/SJIT decline for handle/out shim calls in loops ─────────────
    loop = decl_lib + (
        'letx win: create_window(64, 48, "jit")\n'
        'assert(win != none)\n'
        'letx acc: 0\n'
        'letx i: 0\n'
        'letx k: 0\n'
        'letx a: 0\n'
        'letx b: 0\n'
        'cycle while i <| 100: [\n'
        '  inject_event(win, 3, i, i + 1)\n'
        '  poll_event(win, &k, &a, &b)\n'
        '  fill_rect(win, 0, 0, 1, 1, i)\n'
        '  acc = acc + a + get_pixel(win, 0, 0)\n'
        '  i = i + 1\n'
        ']\n'
        'destroy_window(win)\n'
        'write("acc=" + str(acc))\n'
    )
    pj = run_script(tmp, "loop.bx", loop,
                    extra_env={"BLOOMX_JIT_LOOP_STATS": "1",
                               "BLOOMX_JIT_FUNC_STATS": "1",
                               "BLOOMX_SJIT": "1"})
    stat_txt = pj.stderr
    declined = ("compiled=0" in stat_txt) or ("native=0" in stat_txt)
    check(pj.returncode == 0 and pj.stdout.strip() == "acc=9900" and declined,
          "handle/out shim calls in a loop decline JIT/SJIT and stay correct",
          pj.stdout + stat_txt)

    # ── 4. .bxc cache cold/warm parity ─────────────────────────────────────
    cdir = os.path.join(tmp, "cache")
    os.makedirs(cdir, exist_ok=True)
    write(os.path.join(tmp, "gfx_bridge.bx"), decl_lib)
    write(os.path.join(tmp, "cache_main.bx"),
          'resonate "gfx_bridge.bx"\n'
          'letx win: create_window(16, 16, "cache")\n'
          'assert(win != none)\n'
          'clear(win, 16711680)\n'
          'letx k: 0\nletx a: 0\nletx b: 0\n'
          'inject_event(win, 4, 3, 4)\n'
          'letx r: poll_event(win, &k, &a, &b)\n'
          'write(str(get_pixel(win, 0, 0)) + "," + str(r) + "," + str(k) + "," + str(a) + "," + str(b))\n'
          'destroy_window(win)\n')
    envc = base_env({"BLOOMX_CACHE_DIR": cdir})
    r1 = subprocess.run([BIN, "cache_main.bx"], cwd=tmp, env=envc,
                        capture_output=True, text=True, timeout=60)
    r2 = subprocess.run([BIN, "cache_main.bx"], cwd=tmp, env=envc,
                        capture_output=True, text=True, timeout=60)
    check(r1.returncode == 0 and r2.returncode == 0 and
          r1.stdout == r2.stdout == "16711680,1,4,3,4\n",
          "bxcache cold/warm parity with shim bridge", r1.stdout + r1.stderr + r2.stdout + r2.stderr)

    # ── 5. help() on a shim foreign function ───────────────────────────────
    p = run_script(tmp, "help.bx", decl_lib + 'help(fill_rect)\nwrite("ok")\n')
    check(p.returncode == 0 and "fill_rect" in p.stdout and p.stdout.strip().endswith("ok"),
          "help() on a shim foreign function", p.stdout + p.stderr)

    # ── 6. differential oracle: JIT+SJIT vs VM-only vs ASan/UBSan ──────────
    p_norm = run_script(tmp, "oracle.bx", decl_lib + CORE)
    lanes = [("default", p_norm)]
    if VM_BIN:
        p_vm = run_script(tmp, "oracle_vm.bx", decl_lib + CORE, binpath=VM_BIN)
        lanes.append(("vm-only", p_vm))
        check(p_vm.returncode == 0 and p_vm.stdout == p_norm.stdout and p_vm.stderr == "",
              "VM-only build matches default byte-for-byte", repr(p_vm.stdout) + repr(p_vm.stderr))
    if ASAN_BIN and ASAN_LIB:
        asan_decl = bridge_decl(ASAN_LIB)
        p_as = run_script(tmp, "oracle_asan.bx", asan_decl + CORE, binpath=ASAN_BIN,
                          extra_env={"ASAN_OPTIONS": "detect_leaks=1:abort_on_error=1",
                                     "UBSAN_OPTIONS": "print_stacktrace=1:halt_on_error=1"})
        leaked = ("AddressSanitizer" in p_as.stderr or
                  "LeakSanitizer" in p_as.stderr or
                  "runtime error:" in p_as.stderr)
        check(p_as.returncode == 0 and p_as.stdout == p_norm.stdout and
              p_as.stderr == "" and not leaked,
              "ASan/UBSan build + ASan shim: identical output, zero errors, zero leaks",
              repr(p_as.stdout) + " stderr=" + repr(p_as.stderr))

    print()
    print("  Results: %d passed, %d failed" % (passes, fails))
    return 0 if fails == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
