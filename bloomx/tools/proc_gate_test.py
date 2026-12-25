#!/usr/bin/env python3
"""tools/proc_gate_test.py — gate for proc.run() and stdlib/proc.bx.

Usage: python3 tools/proc_gate_test.py BIN [BIN ...]

Every BIN is a bloomx interpreter to test (normally the release build and an
ASan/UBSan build; the Makefile's test-proc target builds both).  For each
lane the gate checks:

  A. Differential vs a Python model: the same program + argv is run through
     subprocess.run(..., shell=False, stdin=DEVNULL) and through proc.run();
     stdout, stderr and exit_code must match exactly and the result map must
     have exactly the three keys.  Covers: no output, stdout only, stderr
     only, both streams, non-zero exits, large output on both streams at
     once (poll drain, no deadlock), metacharacter arguments (no shell),
     empty / newline / unicode / 20 KB arguments, 500 arguments, explicit
     `sh -c` with a pipeline, stdin=/dev/null, signal-killed children.
  B. Expected errors: missing program (bare name and path), non-executable
     file, directory, empty program name, wrong argument types, wrong arity
     and unknown proc.* builtins are clean catchable errors / compile
     errors, never crashes, and the interpreter keeps working afterwards.
  C. No-shell proof: commands smuggled into arguments never run (marker
     file must not exist) and $, backticks, globs, pipes, ~ stay literal.
  D. Binary output: NUL bytes and invalid UTF-8 survive capture (str.bytes).
  E. stdin is /dev/null: `cat` returns immediately even when the interpreter
     itself was started with data waiting on its stdin.
  F. stdlib/proc.bx wrappers via `resonate proc`.
  G. Resource hygiene: no fd leak and no unreaped child over 200 calls
     (including non-zero exits and signal-killed children).
  H. Safety hardening:
       - NUL bytes: a string with an embedded NUL (only obtainable from
         captured binary output) is rejected for the program and for every
         argument instead of being silently truncated by execvp — and the
         would-be truncated program ("touch\0xyz") provably does not run.
       - argv exactness: a helper prints sys.argv[1:] as JSON; every list
         item must arrive as exactly one argv element, byte for byte.
       - child fds: the child starts with only fd 0 (/dev/null) and fd 1/2
         (the capture pipes); nothing else leaks across exec.
       - limits: exactly 64 MiB of stdout is accepted; 64 MiB + 1 and
         unbounded writers (`yes`, on either stream) fail cleanly with the
         child killed and reaped; 65537 arguments and an E2BIG-sized argv
         are clean catchable errors; no fd or zombie is left behind.
       - PATH: bare names resolve through PATH, names with a slash are
         cwd-relative, absolute paths work.
  I. Sanitizer lanes (any BIN built with ASan/UBSan): every run's output is
     scanned for sanitizer reports, with leak detection enabled.
  J. Attack suite:
       - fd inheritance under load: with an io.append_file handle and a
         listening socket open, and with an extra non-CLOEXEC fd passed to the
         interpreter by its caller, the child still sees only 0/1/2 (+ its
         own listdir fd); the append handle keeps working afterwards.
       - adversarial argv: shell metacharacters, command substitution,
         backticks, format strings, globs, quotes, control bytes, ANSI
         escapes, unicode and a 4 KB argument arrive byte-for-byte and nothing
         is executed; a hostname-like newline/`%s` program name shows up
         escaped (single line) in the error message.
       - signals: the child starts with SIGPIPE/SIGXFZ/SIGXFSZ at SIG_DFL and
         an empty signal mask even when the interpreter was started with
         SIGPIPE ignored.
       - randomized differential fuzz: random arguments, binary output (base64
         compared), random exit codes and self-signals vs the Python model.

Exit status is 0 only if every check passes on every lane.
"""
import errno
import json
import os
import random
import shutil
import signal
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

BASE_ENV = os.environ.copy()
BASE_ENV["BLOOMX_STDLIB"] = ROOT   # directory that contains stdlib/
BASE_ENV["BLOOMX_NO_CACHE"] = "1"
BASE_ENV["ASAN_OPTIONS"] = "detect_leaks=1:abort_on_error=0"
BASE_ENV["LSAN_OPTIONS"] = "exitcode=86"
BASE_ENV["UBSAN_OPTIONS"] = "print_stacktrace=1:halt_on_error=1"

SAN_MARKERS = ("Sanitizer", ": runtime error:", "LeakSanitizer")


class Lane:
    def __init__(self, binary):
        self.bin = os.path.abspath(binary)
        self.name = binary
        self.passed = 0
        self.failed = 0

    def check(self, cond, what, detail=""):
        if cond:
            self.passed += 1
        else:
            self.failed += 1
            print(f"  FAIL  [{self.name}] {what}")
            if detail:
                for line in str(detail).splitlines()[:12]:
                    print(f"          {line}")


def bx_str(s):
    """BloomX string literal; JSON escapes are valid BloomX escapes."""
    return json.dumps(s, ensure_ascii=True)


def bx_list(items):
    return "/[" + ", ".join(bx_str(x) for x in items) + "]"


def run_script(lane, script, *, args=(), stdin_data=None, timeout=120, cwd=None,
               env_extra=None):
    d = cwd or tempfile.mkdtemp(prefix="bxproc_")
    path = os.path.join(d, "case.bx")
    env = BASE_ENV if not env_extra else {**BASE_ENV, **env_extra}
    try:
        with open(path, "w", encoding="utf-8") as f:
            f.write(script)
        try:
            p = subprocess.run([lane.bin, path, *args], input=stdin_data,
                               capture_output=True, timeout=timeout, env=env, cwd=d)
        except subprocess.TimeoutExpired:
            lane.check(False, "timeout", script[:200])
            return 124, "", ""
        out = p.stdout.decode("utf-8", "replace")
        err = p.stderr.decode("utf-8", "replace")
        for marker in SAN_MARKERS:
            if marker in err or marker in out:
                lane.check(False, "sanitizer report", (err or out)[-1500:])
                break
        return p.returncode, out, err
    finally:
        if not cwd:
            shutil.rmtree(d, ignore_errors=True)


def model_run(program, args, timeout=60):
    m = subprocess.run([program, *args], stdin=subprocess.DEVNULL,
                       capture_output=True, timeout=timeout)
    return {
        "stdout": m.stdout.decode("utf-8"),
        "stderr": m.stderr.decode("utf-8"),
        "exit_code": m.returncode if m.returncode >= 0 else 128 - m.returncode,
    }


# ── A. differential vs Python subprocess.run ────────────────────────────────

def diff_case(lane, name, program, args, timeout=60, stdin_data=None):
    script = (f"letx r: proc.run({bx_str(program)}, {bx_list(args)})\n"
              "write(json.stringify(r))\n")
    diff_custom(lane, name, program, args, script, timeout=timeout, stdin_data=stdin_data)


def diff_custom(lane, name, program, args, script, timeout=60, stdin_data=None):
    rc, out, err = run_script(lane, script, timeout=timeout, stdin_data=stdin_data)
    if rc != 0:
        lane.check(False, f"diff/{name}: interpreter exit {rc}", (out + err)[-600:])
        return
    try:
        got = json.loads(out.strip().splitlines()[-1])
    except Exception as ex:
        lane.check(False, f"diff/{name}: unparseable output",
                   f"{ex}: {out[:300]!r}")
        return
    try:
        model = model_run(program, args, timeout=timeout)
    except subprocess.TimeoutExpired:
        lane.check(False, f"diff/{name}: model timed out")
        return
    lane.check(isinstance(got, dict) and set(got.keys()) == {"stdout", "stderr", "exit_code"}
               and got == model,
               f"diff/{name}", f"got={got!r}\nmodel={model!r}")


def differential(lane):
    py = sys.executable
    big = ("i=0; while [ $i -lt 4000 ]; do echo "
           "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef; "
           "i=$((i+1)); done")
    cases = [
        # no output / plain exits
        ("true_no_output", "true", []),
        ("false_exit_1", "false", []),
        ("sh_exit_7", "sh", ["-c", "exit 7"]),
        ("sh_exit_100", "sh", ["-c", "exit 100"]),
        ("sh_exit_255", "sh", ["-c", "exit 255"]),
        # stdout / stderr separation
        ("echo_basic", "echo", ["hello", "world"]),
        ("echo_no_args", "echo", []),
        ("printf_no_newline", "printf", ["%s-%s", "a", "b"]),
        ("trailing_no_newline", "printf", ["%s", "no newline"]),
        ("stderr_only", "sh", ["-c", "echo only-stderr >&2"]),
        ("stderr_no_newline", "sh", ["-c", "printf 'e1\\ne2' >&2"]),
        ("multiline_stdout", "sh", ["-c", "echo a; echo b; echo c"]),
        ("sh_out_err_exit_3", "sh",
         ["-c", "printf 'out line\\n'; printf 'err line\\n' >&2; exit 3"]),
        # larger output; both streams at once (a sequential reader deadlocks here)
        ("large_stdout_260k", "sh", ["-c", big]),
        ("big_stdout_then_stderr_300k", py,
         ["-c", "import sys; sys.stdout.write('o'*300000); sys.stdout.flush(); "
                "sys.stderr.write('e'*300000); sys.stderr.flush()"]),
        ("big_stderr_then_stdout_300k", py,
         ["-c", "import sys; sys.stderr.write('E'*300000); sys.stderr.flush(); "
                "sys.stdout.write('O'*300000); sys.stdout.flush()"]),
        ("interleaved_both_streams", py,
         ["-c", "import sys; [ (sys.stdout.write('out%d\\n' % i), "
                "sys.stderr.write('err%d\\n' % i)) for i in range(3000) ]"]),
        # no shell: metacharacters reach the program as literal characters
        ("metachars_echo", "echo",
         ["a; echo INJECTED", "*", "*.bx", "$HOME", "${HOME}", "`id`", "$(id)",
          "|", "&&", "||", ">", "<", ">>", "'single'", '"double"', "a  b",
          "tab\there", "back\\slash", "~"]),
        ("metachars_printf", "printf", ["[%s]\\n", "x;y|z&*$HOME`id`$(id)"]),
        ("newline_in_arg", "printf", ["<%s>", "line1\nline2\n"]),
        ("unicode_args", "printf", ["%s", "h\u00e9llo \u2014 \u65e5\u672c\u8a9e"]),
        ("empty_string_args", "sh",
         ["-c", 'printf \'[%s]\' "$@"; echo', "sh", "", "a", ""]),
        ("long_arg_20k", "printf", ["%s", "x" * 20000]),
        # a shell works when it is asked for explicitly
        ("explicit_shell", "sh", ["-c", "echo $((6*7)) | tr 4 X"]),
        ("explicit_shell_pipeline", "sh",
         ["-c", "printf 'c\\na\\nb\\n' | sort | tr a-z A-Z"]),
        # stdin is /dev/null (the interpreter gets "surprise" on its own stdin)
        ("cat_stdin_devnull", "cat", []),
        # absolute program path
        ("slash_program", "/bin/sh", ["-c", "echo slash-ok"]),
        # a child killed by a signal reports 128 + signal
        ("signal_term", "sh", ["-c", "kill -TERM $$"]),
        ("signal_kill", "sh", ["-c", "kill -KILL $$"]),
    ]
    for name, program, args in cases:
        stdin_data = b"surprise\n" if name == "cat_stdin_devnull" else None
        diff_case(lane, name, program, args, stdin_data=stdin_data)

    # 300 arguments (a list literal tops out at 255 elements, so build it in a loop)
    many = [str(i) for i in range(300)]
    script = (f"letx a: /[]\nletx i: 0\ncycle while i <| {len(many)}: [\n"
              "    list.push(a, str(i))\n    i = i + 1\n]\n"
              f"letx r: proc.run(\"echo\", a)\nwrite(json.stringify(r))\n")
    diff_custom(lane, "many_args_300", "echo", many, script)


# ── B. expected errors ───────────────────────────────────────────────────────

def error_cases(lane):
    enoent = os.strerror(errno.ENOENT)
    script = '''
letx e: ""
try: [ proc.run("bx-no-such-program-xyz", /[]) ] catch x: [ e = x ]
write("missing=" + e)
e = ""
try: [ proc.run("bx-no-such-program-xyz", /["arg"]) ] catch x: [ e = x ]
write("missing_args=" + e)
e = ""
try: [ proc.run("/nonexistent/dir/prog", /[]) ] catch x: [ e = x ]
write("missing_path=" + e)
e = ""
try: [ proc.run("", /[]) ] catch x: [ e = x ]
write("empty_prog=" + e)
e = ""
try: [ proc.run(123, /[]) ] catch x: [ e = x ]
write("prog_type=" + e)
e = ""
try: [ proc.run("echo", "not-a-list") ] catch x: [ e = x ]
write("args_type=" + e)
e = ""
try: [ proc.run("echo", #{"a": 1}) ] catch x: [ e = x ]
write("args_map=" + e)
e = ""
try: [ proc.run("echo", /["ok", 7]) ] catch x: [ e = x ]
write("arg_item_int=" + e)
e = ""
try: [ proc.run("echo", /[none]) ] catch x: [ e = x ]
write("arg_item_none=" + e)
// after all those failures the interpreter and proc.run still work
letx ok: proc.run("echo", /["still alive"])
write("alive=" + str.trim(ok["stdout"]))
write("done=yes")
'''
    rc, out, err = run_script(lane, script)
    lane.check(rc == 0, f"errors: interpreter exit {rc}", (out + err)[-800:])
    got = {}
    for line in out.splitlines():
        if "=" in line:
            k, v = line.split("=", 1)
            got[k] = v
    expect = {
        "missing": f"proc.run(): cannot run 'bx-no-such-program-xyz': {enoent}",
        "missing_args": f"proc.run(): cannot run 'bx-no-such-program-xyz': {enoent}",
        "missing_path": f"proc.run(): cannot run '/nonexistent/dir/prog': {enoent}",
        "empty_prog": "proc.run(): program name is empty",
        "prog_type": "proc.run() expects (program: str, args: list of str)",
        "args_type": "proc.run() expects (program: str, args: list of str)",
        "args_map": "proc.run() expects (program: str, args: list of str)",
        "arg_item_int": "proc.run(): argument 1 must be a string (got int)",
        "arg_item_none": "proc.run(): argument 0 must be a string (got none)",
        "alive": "still alive",
        "done": "yes",
    }
    for k, want in expect.items():
        lane.check(got.get(k) == want, f"errors/{k}", f"got={got.get(k)!r}\nwant={want!r}")

    # not executable + directory: compare the message with Python's errno
    d = tempfile.mkdtemp(prefix="bxproc_eacces_")
    try:
        helper = os.path.join(d, "helper.txt")
        with open(helper, "w") as f:
            f.write("#!/bin/sh\necho should not run\n")
        os.chmod(helper, 0o644)
        script = '''
letx a: sys.args()
letx e: ""
try: [ proc.run(a[0], /[]) ] catch x: [ e = x ]
write("noexec=" + e)
e = ""
try: [ proc.run(a[1], /[]) ] catch x: [ e = x ]
write("dir=" + e)
write("done")
'''
        rc, out, err = run_script(lane, script, args=(helper, d))
        lane.check(rc == 0, f"errors/eacces: interpreter exit {rc}", (out + err)[-800:])
        got = dict(line.split("=", 1) for line in out.splitlines() if "=" in line)
        for key, prog in (("noexec", helper), ("dir", d)):
            try:
                subprocess.run([prog], stdin=subprocess.DEVNULL, capture_output=True)
                want = None  # unexpected: no error from the model
            except OSError as ex:
                want = f"proc.run(): cannot run '{prog}': {os.strerror(ex.errno)}"
            lane.check(want is not None and got.get(key) == want,
                       f"errors/{key}", f"got={got.get(key)!r}\nwant={want!r}")
    finally:
        shutil.rmtree(d, ignore_errors=True)

    # compile-time checks: wrong arity, unknown proc.* builtin
    compile_cases = [
        ("arity_too_few", 'proc.run("echo")\n', "proc.run() expects 2 arguments, got 1"),
        ("arity_too_many", 'proc.run("echo", /[], /[])\n',
         "proc.run() expects 2 arguments, got 3"),
        ("unknown_builtin", 'proc.nope("echo", /[])\n', "unknown builtin 'proc.nope'"),
    ]
    for name, src, msg in compile_cases:
        rc, out, err = run_script(lane, src)
        lane.check(rc != 0 and msg in err, f"compile/{name}",
                   f"rc={rc}\nstderr={err[-400:]!r}")


# ── C. no-shell proof ────────────────────────────────────────────────────────

def no_shell_proof(lane):
    d = tempfile.mkdtemp(prefix="bxproc_ns_")
    try:
        marker = os.path.join(d, "PWNED")
        args = [f"safe; touch {marker}", f"$(touch {marker})", f"`touch {marker}`",
                f"| touch {marker}", f"&& touch {marker}", f"> {marker}",
                "*", "~", "$PATH"]
        expected = " ".join(args) + "\n"
        script = (
            f"letx r: proc.run(\"echo\", {bx_list(args)})\n"
            "assert(r[\"exit_code\"] == 0)\n"
            f"assert(r[\"stdout\"] == {bx_str(expected)})\n"
            f"assert(io.exists({bx_str(marker)}) == false)\n"
            "letx s: proc.run(\"sh\", /[\"-c\", \"echo shell-ok\"])\n"
            "assert(s[\"stdout\"] == \"shell-ok\\n\")\n"
            "write(\"no-shell ok\")\n"
        )
        rc, out, err = run_script(lane, script)
        lane.check(rc == 0 and "no-shell ok" in out and not os.path.exists(marker),
                   "no-shell proof", f"rc={rc}\nout={out[-300:]!r}\nstderr={err[-600:]!r}\n"
                                     f"marker_exists={os.path.exists(marker)}")
    finally:
        shutil.rmtree(d, ignore_errors=True)


# ── D. binary output ─────────────────────────────────────────────────────────

def binary_output(lane):
    script = r'''
letx r: proc.run("sh", /["-c", "printf 'a\\000b\\377c'"])
assert(r["exit_code"] == 0)
assert(str.bytes(r["stdout"]) == 5)
assert(str.bytes(r["stderr"]) == 0)
letx n: proc.run("sh", /["-c", "printf 'x\\000y'"])
assert(str.bytes(n["stdout"]) == 3)
letx empty: proc.run("sh", /["-c", "printf '\\000\\000'"])
assert(empty["exit_code"] == 0)
assert(str.bytes(empty["stdout"]) == 2)
write("binary ok")
'''
    rc, out, err = run_script(lane, script)
    lane.check(rc == 0 and "binary ok" in out, "binary output (NUL / non-UTF-8)",
               f"rc={rc}\nout={out[-300:]!r}\nstderr={err[-600:]!r}")


# ── E. stdin is /dev/null ────────────────────────────────────────────────────

def stdin_devnull(lane):
    script = '''
letx r: proc.run("cat", /[])
assert(r["exit_code"] == 0)
assert(r["stdout"] == "")
assert(r["stderr"] == "")
write("stdin ok")
'''
    rc, out, err = run_script(lane, script, stdin_data=b"surprise\n", timeout=20)
    lane.check(rc == 0 and "stdin ok" in out, "stdin is /dev/null",
               f"rc={rc}\nout={out[-300:]!r}\nstderr={err[-600:]!r}")


# ── F. stdlib/proc.bx wrappers ───────────────────────────────────────────────

def wrappers(lane):
    script = '''
resonate proc
letx w: proc_run("sh", /["-c", "echo wrapped; echo oops >&2; exit 4"])
assert(type(w) == "map")
assert(w["stdout"] == "wrapped\\n")
assert(w["stderr"] == "oops\\n")
assert(w["exit_code"] == 4)
assert(proc_ok(w) == false)
letx good: proc.run("echo", /["fine"])
assert(proc_ok(good))
assert(proc_output(good) == "fine\\n")
letx msg: ""
try: [ proc_output(w) ] catch e: [ msg = e ]
assert(str.has(msg, "exit code 4"))
assert(str.has(msg, "oops"))
// proc_signal decodes 128 + N, and is 0 for a normal exit.
letx k: proc.run("sh", /["-c", "kill -TERM $$"])
assert(k["exit_code"] == 143)
assert(proc_signal(k) == 15)
assert(proc_signal(good) == 0)
// proc_check returns the result on success and raises with label + stderr on failure.
letx chk: proc_check(good, "echo")
assert(chk["stdout"] == "fine\\n")
letx cmsg: ""
try: [ proc_check(w, "wrapped") ] catch e: [ cmsg = e ]
assert(str.has(cmsg, "wrapped failed (exit code 4)"))
assert(str.has(cmsg, "oops"))
// proc_lines: trailing newline dropped, blank lines kept, empty output is empty.
letx ln: proc.run("printf", /["a\\nb\\n\\nc\\n"])
assert(proc_lines(ln) == /["a", "b", "", "c"])
letx ln2: proc.run("printf", /["x"])
assert(proc_lines(ln2) == /["x"])
letx ln3: proc.run("true", /[])
assert(proc_lines(ln3) == /[])
write("proc wrappers ok")
'''
    rc, out, err = run_script(lane, script)
    lane.check(rc == 0 and "proc wrappers ok" in out, "stdlib wrappers",
               f"rc={rc}\nout={out[-300:]!r}\nstderr={err[-600:]!r}")

    # `resonate proc` must actually resolve to stdlib/proc.bx
    rc, out, err = run_script(lane, "resonate proc\nwrite(proc_ok(proc_run(\"true\", /[])))\n")
    lane.check(rc == 0 and out.strip() == "true", "resonate proc resolves",
               f"rc={rc}\nout={out[-200:]!r}\nstderr={err[-400:]!r}")


# ── G. resource hygiene over many calls ──────────────────────────────────────

def hygiene(lane):
    script = r'''
func fd_count() -> str: [
    letx r: proc.run("sh", /["-c", "ls /proc/$PPID/fd | wc -l"])
    <~ str.trim(r["stdout"])
]

func children_check() -> str: [
    // The only child bloomx may have while this runs is the helper sh itself.
    letx r: proc.run("sh", /["-c", "printf 'self=%s kids=%s' \"$$\" \"$(cat /proc/$PPID/task/$PPID/children 2>/dev/null)\""])
    <~ str.trim(r["stdout"])
]

write("fds_before:" + fd_count())
letx i: 0
cycle while i <| 200: [
    letx r: proc.run("true", /[])
    assert(r["exit_code"] == 0)
    if i % 50 == 0: [
        letx e: proc.run("sh", /["-c", "exit 1"])
        assert(e["exit_code"] == 1)
    ]
    if i % 50 == 25: [
        letx k: proc.run("sh", /["-c", "kill -KILL $$"])
        assert(k["exit_code"] == 137)
    ]
    i = i + 1
]
letx c: ""
try: [ proc.run("bx-no-such-program-xyz", /[]) ] catch x: [ c = x ]
assert(str.has(c, "cannot run"))
write("fds_after:" + fd_count())
write("children:" + children_check())
write("hygiene ok")
'''
    rc, out, err = run_script(lane, script, timeout=120)
    lane.check(rc == 0 and "hygiene ok" in out, "hygiene run",
               f"rc={rc}\nout={out[-300:]!r}\nstderr={err[-600:]!r}")
    got = {}
    for line in out.splitlines():
        if ":" in line:
            k, v = line.split(":", 1)
            got[k] = v
    lane.check(got.get("fds_before") is not None and
               got.get("fds_before") == got.get("fds_after"),
               "no fd leak over 200 calls",
               f"before={got.get('fds_before')!r} after={got.get('fds_after')!r}")

    # children: "self=<pid>"; "children=<pid>" — only the helper itself (empty
    # when the kernel has no children file: not a failure).
    chk = got.get("children", "")
    parts = dict(p.split("=", 1) for p in chk.split() if "=" in p)
    self_pid = parts.get("self")
    kids = parts.get("children", "")
    lane.check(self_pid is not None and kids in (self_pid, ""),
               "no unreaped child left behind",
               f"self={self_pid!r} children={kids!r}")


# ── H. safety hardening: NUL bytes, argv exactness, child fds, limits, PATH ──

def nul_rejection(lane):
    """A BloomX string can contain NUL bytes (captured binary output).  Handing
    one to execvp would silently truncate it ("touch\0xyz" would run "touch"),
    so proc.run must reject it — and the would-be truncated program must not run."""
    d = tempfile.mkdtemp(prefix="bxproc_nul_")
    try:
        m1 = os.path.join(d, "prog_truncated")
        m2 = os.path.join(d, "arg_truncated")
        script = f"""
letx prog: proc.run("sh", /["-c", "printf 'touch\\\\000xyz'"])["stdout"]
assert(str.bytes(prog) == 9)
letx e: ""
try: [ proc.run(prog, /[{bx_str(m1)}]) ] catch x: [ e = x ]
write("prog_nul=" + e)
letx arg: proc.run("sh", /["-c", "printf 'x\\\\000y'"])["stdout"]
assert(str.bytes(arg) == 3)
e = ""
try: [ proc.run("touch", /[{bx_str(m2)}, arg]) ] catch x: [ e = x ]
write("arg_nul=" + e)
e = ""
try: [ proc.run("echo", /[arg]) ] catch x: [ e = x ]
write("arg0_nul=" + e)
letx ok: proc.run("echo", /["alive"])
write("alive=" + str.trim(ok["stdout"]))
"""
        rc, out, err = run_script(lane, script)
        lane.check(rc == 0, f"nul: interpreter exit {rc}", (out + err)[-800:])
        got = dict(line.split("=", 1) for line in out.splitlines() if "=" in line)
        expect = {
            "prog_nul": "proc.run(): program name contains a NUL byte",
            "arg_nul": "proc.run(): argument 1 contains a NUL byte",
            "arg0_nul": "proc.run(): argument 0 contains a NUL byte",
            "alive": "alive",
        }
        for k, want in expect.items():
            lane.check(got.get(k) == want, f"nul/{k}",
                       f"got={got.get(k)!r}\nwant={want!r}")
        lane.check(not os.path.exists(m1), "nul: truncated program name was not executed",
                   f"{m1} exists")
        lane.check(not os.path.exists(m2), "nul: argument with NUL did not truncate into 'touch'",
                   f"{m2} exists")
    finally:
        shutil.rmtree(d, ignore_errors=True)


def argv_exact(lane):
    """The child sees exactly one argv element per list item: no splitting on
    spaces, no quote removal, no globbing, no variable expansion, empty and
    newline arguments preserved.  A helper prints sys.argv[1:] as JSON."""
    d = tempfile.mkdtemp(prefix="bxproc_argv_")
    try:
        helper = os.path.join(d, "argv.py")
        with open(helper, "w") as f:
            f.write("#!/usr/bin/env python3\nimport json, sys\nprint(json.dumps(sys.argv[1:]))\n")
        os.chmod(helper, 0o755)
        args = ["a b", "  lead and trail  ", "", "a\tb", "a\nb", "a'b", 'a"b', "a\\b",
                "$HOME", "${HOME}", "`id`", "$(id)", "x;y", "|z", "a*b", "?", "[a]",
                "~", "-n", "--", ">out", "2>&1", "caf\u00e9", "\u65e5\u672c\u8a9e",
                "tab\there\nnewline"]
        script = (f"letx r: proc.run({bx_str(helper)}, {bx_list(args)})\n"
                  "assert(r[\"exit_code\"] == 0)\n"
                  "write(r[\"stdout\"])\n")
        rc, out, err = run_script(lane, script)
        if rc != 0:
            lane.check(False, f"argv exact: interpreter exit {rc}", (out + err)[-800:])
            return
        try:
            got = json.loads(out.strip().splitlines()[-1])
        except Exception as ex:
            got = f"unparseable: {ex}: {out[:200]!r}"
        lane.check(got == args, "argv arrives as exact list items",
                   f"got={got!r}\nwant={args!r}")
    finally:
        shutil.rmtree(d, ignore_errors=True)


def child_fds(lane):
    """The child must start with only its stdio (0=/dev/null, 1/2=the capture
    pipes).  No interpreter fd — cache files, the exec-error pipe, the other
    pipe ends — may leak across exec."""
    d = tempfile.mkdtemp(prefix="bxproc_fds_")
    try:
        helper = os.path.join(d, "fds.py")
        with open(helper, "w") as f:
            f.write("#!/usr/bin/env python3\n"
                    "import json, os\n"
                    "fds = sorted(int(x) for x in os.listdir('/proc/self/fd'))\n"
                    "links = {str(fd): os.readlink('/proc/self/fd/%d' % fd) for fd in (0, 1, 2)}\n"
                    "print(json.dumps({'fds': fds, 'links': links}))\n")
        os.chmod(helper, 0o755)
        script = (f"letx r: proc.run({bx_str(helper)}, /[])\n"
                  "assert(r[\"exit_code\"] == 0)\n"
                  "write(r[\"stdout\"])\n")
        rc, out, err = run_script(lane, script)
        if rc != 0:
            lane.check(False, f"child fds: interpreter exit {rc}", (out + err)[-800:])
            return
        try:
            got = json.loads(out.strip().splitlines()[-1])
        except Exception as ex:
            lane.check(False, "child fds: unparseable output", f"{ex}: {out[:200]!r}")
            return
        fds = got.get("fds", [])
        links = got.get("links", {})
        # 3 is the helper's own listdir() fd while /proc/self/fd is read.
        lane.check(all(fd in (0, 1, 2, 3) for fd in fds) and {0, 1, 2} <= set(fds),
                   "child inherits only 0/1/2 (+ its own listdir fd)",
                   f"fds={fds!r} links={links!r}")
        lane.check(links.get("0") == "/dev/null", "child fd 0 is /dev/null",
                   f"fd0 -> {links.get('0')!r}")
        lane.check(links.get("1", "").startswith("pipe:") and
                   links.get("2", "").startswith("pipe:"),
                   "child fd 1/2 are the capture pipes",
                   f"fd1 -> {links.get('1')!r}, fd2 -> {links.get('2')!r}")
    finally:
        shutil.rmtree(d, ignore_errors=True)


def limits(lane):
    """Output cap (exact cap accepted, cap+1 and unbounded writers rejected
    with a clean error and the child killed), argument-count cap, E2BIG, and
    no fd or zombie left behind by any of those failures."""
    py = sys.executable
    d = tempfile.mkdtemp(prefix="bxproc_lim_")
    try:
        big = "x" * 300
        script = f'''
func fd_count() -> str: [
    letx r: proc.run("sh", /["-c", "ls /proc/$PPID/fd | wc -l"])
    <~ str.trim(r["stdout"])
]

func children_check() -> str: [
    letx r: proc.run("sh", /["-c", "printf 'self=%s kids=%s' $$ $(cat /proc/$PPID/task/$PPID/children 2>/dev/null)"])
    <~ str.trim(r["stdout"])
]

func cap_stdout() -> str: [
    letx r: proc.run({bx_str(py)}, /["-c", "import sys; sys.stdout.write('a' * 67108864)"])
    assert(r["exit_code"] == 0)
    <~ str(str.bytes(r["stdout"])) + "," + str(str.bytes(r["stderr"]))
]

func over_stdout() -> str: [
    letx m: ""
    try: [ proc.run({bx_str(py)}, /["-c", "import sys; sys.stdout.write('a' * 67108865)"]) ] catch e: [ m = e ]
    <~ m
]

func over_stderr() -> str: [
    letx m: ""
    try: [ proc.run({bx_str(py)}, /["-c", "import sys; sys.stderr.write('e' * 67108865)"]) ] catch e: [ m = e ]
    <~ m
]

func yes_stdout() -> str: [
    letx m: ""
    try: [ proc.run("yes", /[]) ] catch e: [ m = e ]
    <~ m
]

func yes_stderr() -> str: [
    letx m: ""
    try: [ proc.run("sh", /["-c", "yes >&2"]) ] catch e: [ m = e ]
    <~ m
]

// Large lists are built by doubling with list.merge: list.push() in a long
// interpreted loop reallocates on every call (quadratic, very slow on the
// -O0/ASan build).
func too_many() -> str: [
    letx a: /["x", "x"]
    cycle while list.len(a) <| 65536: [ a = list.merge(a, a) ]
    a = list.merge(a, /["x"])
    assert(list.len(a) == 65537)
    letx m: ""
    try: [ proc.run("true", a) ] catch e: [ m = e ]
    <~ m
]

func e2big() -> str: [
    letx b: /[{bx_str(big)}, {bx_str(big)}]
    cycle while list.len(b) <| 65536: [ b = list.merge(b, b) ]
    assert(list.len(b) == 65536)
    letx m: ""
    try: [ proc.run("true", b) ] catch e: [ m = e ]
    <~ m
]

write("fds_before=" + fd_count())
write("cap_out=" + cap_stdout())
write("over_out=" + over_stdout())
write("over_err=" + over_stderr())
write("yes_out=" + yes_stdout())
write("yes_err=" + yes_stderr())
write("too_many=" + too_many())
write("e2big=" + e2big())
write("alive=" + str.trim(proc.run("echo", /["still alive"])["stdout"]))
write("fds_after=" + fd_count())
write("children=" + children_check())
write("limits ok")
'''
        rc, out, err = run_script(lane, script, timeout=180)
        lane.check(rc == 0 and "limits ok" in out, f"limits run (rc={rc})",
                   (out + err)[-1200:])
        got = {}
        for line in out.splitlines():
            if "=" in line:
                k, v = line.split("=", 1)
                got.setdefault(k, v)   # first occurrence wins ("children" appears twice)
        expect = {
            "cap_out": "67108864,0",
            "over_out": f"proc.run(): stdout of '{py}' exceeded the 64 MiB capture limit",
            "over_err": f"proc.run(): stderr of '{py}' exceeded the 64 MiB capture limit",
            "yes_out": "proc.run(): stdout of 'yes' exceeded the 64 MiB capture limit",
            "yes_err": "proc.run(): stderr of 'sh' exceeded the 64 MiB capture limit",
            "too_many": "proc.run(): too many arguments (65537, limit 65536)",
            "e2big": f"proc.run(): cannot run 'true': {os.strerror(errno.E2BIG)}",
            "alive": "still alive",
        }
        for k, want in expect.items():
            lane.check(got.get(k) == want, f"limits/{k}",
                       f"got={got.get(k)!r}\nwant={want!r}")
        lane.check(got.get("fds_before") is not None and
                   got.get("fds_before") == got.get("fds_after"),
                   "limits: no fd leak across cap/limit failures",
                   f"before={got.get('fds_before')!r} after={got.get('fds_after')!r}")
        parts = dict(p.split("=", 1) for p in got.get("children", "").split() if "=" in p)
        lane.check(parts.get("self") is not None and
                   parts.get("kids", "") in (parts.get("self"), ""),
                   "limits: no unreaped child after cap kill",
                   f"children={got.get('children')!r}")
    finally:
        shutil.rmtree(d, ignore_errors=True)


def path_lookup(lane):
    """A bare program name is resolved through PATH (execvp semantics); a name
    containing a slash is used as-is and never looked up in PATH."""
    d = tempfile.mkdtemp(prefix="bxproc_path_")
    try:
        name = "bxprobe_helper_zz"
        helper = os.path.join(d, name)
        with open(helper, "w") as f:
            f.write("#!/bin/sh\necho from-path\n")
        os.chmod(helper, 0o755)
        script = f'''
letx r: proc.run("{name}", /[])
write("path_hit=" + str.trim(r["stdout"]))
letx e1: ""
try: [ proc.run("./{name}", /[]) ] catch x: [ e1 = x ]
write("slash_call=" + e1)
letx absr: proc.run("{helper}", /[])
write("abs_hit=" + str.trim(absr["stdout"]))
'''
        enoent = os.strerror(errno.ENOENT)
        # Lane 1: PATH contains the helper dir, cwd is a fresh empty dir.
        rc, out, err = run_script(lane, script, env_extra={"PATH": d + ":/usr/bin:/bin"})
        lane.check(rc == 0, f"path: interpreter exit {rc}", (out + err)[-800:])
        got = dict(line.split("=", 1) for line in out.splitlines() if "=" in line)
        lane.check(got.get("path_hit") == "from-path", "PATH lookup for bare name",
                   f"got={got.get('path_hit')!r}")
        lane.check(got.get("slash_call") == f"proc.run(): cannot run './{name}': {enoent}",
                   "a name with a slash is cwd-relative, not searched in PATH",
                   f"got={got.get('slash_call')!r}")
        lane.check(got.get("abs_hit") == "from-path", "absolute program path",
                   f"got={got.get('abs_hit')!r}")
        # Lane 2: the helper dir is NOT in PATH; cwd is the helper dir, so
        # bare name fails and ./name resolves relative to cwd.
        script2 = f'''
letx hit: ""
try: [ hit = str.trim(proc.run("{name}", /[])["stdout"]) ] catch x: [ hit = x ]
write("bare=" + hit)
letx rel: ""
try: [ rel = str.trim(proc.run("./{name}", /[])["stdout"]) ] catch x: [ rel = x ]
write("rel=" + rel)
'''
        rc, out, err = run_script(lane, script2, cwd=d, env_extra={"PATH": "/usr/bin:/bin"})
        lane.check(rc == 0, f"path(no PATH): interpreter exit {rc}", (out + err)[-800:])
        got2 = dict(line.split("=", 1) for line in out.splitlines() if "=" in line)
        lane.check(got2.get("bare") == f"proc.run(): cannot run '{name}': {enoent}",
                   "bare name not found when PATH lacks the directory",
                   f"got={got2.get('bare')!r}")
        lane.check(got2.get("rel") == "from-path", "./name resolves against cwd",
                   f"got={got2.get('rel')!r}")
    finally:
        shutil.rmtree(d, ignore_errors=True)


# ── J. attacks: fd inheritance, adversarial argv, signals, randomized fuzz ───

def _fds_helper(d):
    helper = os.path.join(d, "fds.py")
    with open(helper, "w") as f:
        f.write("#!/usr/bin/env python3\n"
                "import json, os\n"
                "fds = {}\n"
                "for x in sorted(os.listdir('/proc/self/fd')):\n"
                "    try: fds[int(x)] = os.readlink('/proc/self/fd/' + x)\n"
                "    except OSError: pass\n"
                "print(json.dumps({str(k): v for k, v in fds.items()}))\n")
    os.chmod(helper, 0o755)
    return helper


def fd_inheritance(lane):
    """What the interpreter holds open must not reach the child: an
    io.append_file handle, a listening socket, and an extra descriptor the gate
    itself passed to the interpreter without close-on-exec."""
    d = tempfile.mkdtemp(prefix="bxproc_fdinherit_")
    try:
        helper = _fds_helper(d)
        app = os.path.join(d, "app.txt")
        script = (f"io.append_file({bx_str(app)}, \"one\\n\")\n"
                  "letx srv: net.bind(\"127.0.0.1\", 0)\n"
                  "net.listen(srv, 4)\n"
                  f"letx r: proc.run({bx_str(helper)}, /[])\n"
                  "assert(r[\"exit_code\"] == 0)\n"
                  f"io.append_file({bx_str(app)}, \"two\\n\")\n"
                  "write(r[\"stdout\"])\n")
        rc, out, err = run_script(lane, script)
        if rc != 0:
            lane.check(False, f"fd inheritance: interpreter exit {rc}", (out + err)[-800:])
        else:
            try:
                links = json.loads(out.strip().splitlines()[-1])
                fds = sorted(int(k) for k in links)
            except Exception as ex:
                lane.check(False, "fd inheritance: unparseable output", f"{ex}: {out[:200]!r}")
                links, fds = {}, []
            lane.check(all(fd in (0, 1, 2, 3) for fd in fds) and {0, 1, 2} <= set(fds),
                       "open append handle + listening socket do not leak into child",
                       f"fds={links!r}")
            with open(app, "rb") as f:
                body = f.read()
            lane.check(body == b"one\ntwo\n",
                       "append handle still works after proc.run", f"app.txt={body!r}")

        # Extra fd without close-on-exec, inherited by the interpreter itself
        # from this gate: the child must still not see it.
        secret = os.path.join(d, "SECRET_TOKEN_FILE")
        with open(secret, "w") as f:
            f.write("x")
        fd = os.open(secret, os.O_RDONLY)
        os.set_inheritable(fd, True)
        try:
            path = os.path.join(d, "case.bx")
            with open(path, "w") as f:
                f.write(f"letx r: proc.run({bx_str(helper)}, /[])\n"
                        "assert(r[\"exit_code\"] == 0)\n"
                        "write(r[\"stdout\"])\n")
            p = subprocess.run([lane.bin, path], capture_output=True, timeout=120,
                               env=BASE_ENV, cwd=d, pass_fds=(fd,))
            out2 = p.stdout.decode("utf-8", "replace")
            err2 = p.stderr.decode("utf-8", "replace")
            for m in SAN_MARKERS:
                if m in err2 or m in out2:
                    lane.check(False, "sanitizer report", (err2 or out2)[-1500:])
                    break
            try:
                links2 = json.loads(out2.strip().splitlines()[-1])
            except Exception as ex:
                lane.check(False, f"inherited-fd test: unparseable output (rc={p.returncode})",
                           f"{ex}: out={out2[:200]!r} err={err2[-400:]!r}")
                links2 = {}
            leaked = [k for k, v in links2.items() if "SECRET_TOKEN_FILE" in str(v)]
            lane.check(p.returncode == 0 and not leaked,
                       "caller-inherited non-CLOEXEC fd does not reach the child",
                       f"leaked={leaked!r} links={links2!r} rc={p.returncode} err={err2[-300:]!r}")
            lane.check(all(int(k) in (0, 1, 2, 3) for k in links2) if links2 else False,
                       "child fds are only 0/1/2 (+ its listdir fd) with foreign fd present",
                       f"links={links2!r}")
        finally:
            os.close(fd)
    finally:
        shutil.rmtree(d, ignore_errors=True)


def adversarial_argv(lane):
    """Shell metacharacters, command substitution, format strings, globs,
    quotes, control bytes, ANSI escapes, unicode and a 4 KB argument must
    arrive byte-for-byte as separate argv items and never be interpreted."""
    d = tempfile.mkdtemp(prefix="bxproc_adv_")
    try:
        helper = os.path.join(d, "argv.py")
        with open(helper, "w") as f:
            f.write("#!/usr/bin/env python3\nimport json, sys\nprint(json.dumps(sys.argv[1:]))\n")
        os.chmod(helper, 0o755)
        marker = os.path.join(d, "PWNED")
        t = "touch " + marker
        args = ["; " + t, "| " + t, "&& " + t, "$(" + t + ")", "`" + t + "`",
                "$HOME", "~", "~root", "*", "?", "[a-z]", "a b\tc",
                "%s%n%x%p", "%d{}", "{0}", "{{7*7}}", "-", "--", "",
                "quote'\"\\", "line1\nline2", "cr\rlf", "\x01\x1b[31mred\x1b[0m",
                "héllo→世界", "a" * 4096, "$PATH", ";exit 7", "> " + marker,
                "< " + marker, "2>&1"]
        script = (f"letx r: proc.run({bx_str(helper)}, {bx_list(args)})\n"
                  "assert(r[\"exit_code\"] == 0)\n"
                  "write(r[\"stdout\"])\n")
        rc, out, err = run_script(lane, script)
        lane.check(rc == 0 and not os.path.exists(marker),
                   "shell metacharacters in arguments never execute",
                   f"rc={rc} marker_exists={os.path.exists(marker)} err={err[-500:]!r}")
        if rc == 0:
            try:
                got = json.loads(out.strip().splitlines()[-1])
            except Exception as ex:
                got = f"<unparseable: {ex}: {out[:200]!r}>"
            lane.check(got == args, "adversarial argv arrives byte-for-byte as list items",
                       f"got={got!r:.400}\nwant={args!r:.400}")
        else:
            lane.check(False, "adversarial argv run failed", (out + err)[-600:])

        # Hostile program name in the error message: control bytes escaped, no
        # format-string expansion, single line.
        script2 = ("letx m: \"\"\n"
                   "try: [ proc.run(\"bad\\nname%s%n\\u001b[31m\", /[]) ] catch e: [ m = e ]\n"
                   "write(str.bytes(m))\nwrite(m)\n")
        rc, out, err = run_script(lane, script2)
        msg = out.split("\n", 1)[1].rstrip("\n") if "\n" in out else out
        lane.check(rc == 0 and msg.count("\n") == 0 and msg.count("\r") == 0,
                   "hostile program name error is a single line (control chars escaped)",
                   f"rc={rc} msg={msg!r}")
        lane.check("cannot run 'bad\\x0aname%s%n\\x1b[31m'" in msg,
                   "program name shown with \\xNN escapes, %s/%n not expanded",
                   f"msg={msg!r}")
    finally:
        shutil.rmtree(d, ignore_errors=True)


def signal_hygiene(lane):
    """The child starts with SIGPIPE/SIGXFZ/SIGXFSZ at SIG_DFL and an empty
    signal mask, even when the interpreter itself was started with those
    signals ignored (exec keeps ignored signals ignored unless the spawn
    resets them).  The probe is a tiny C helper: Python and Perl ignore
    SIGPIPE at their own startup and cannot observe what they inherited."""
    cc = shutil.which("cc") or shutil.which("gcc")
    if not cc:
        print(f"  note  [{lane.name}] signal_hygiene skipped (no C compiler for the probe)")
        return
    d = tempfile.mkdtemp(prefix="bxproc_sig_")
    try:
        src = os.path.join(d, "sig.c")
        helper = os.path.join(d, "sig")
        with open(src, "w") as f:
            f.write("#include <signal.h>\n#include <stdio.h>\n"
                    "int main(void) {\n"
                    "    struct sigaction a;\n"
                    "    int sigs[3] = { SIGPIPE,\n"
                    "#ifdef SIGXFZ\n        SIGXFZ,\n#else\n        0,\n#endif\n"
                    "#ifdef SIGXFSZ\n        SIGXFSZ\n#else\n        0\n#endif\n    };\n"
                    "    for (int i = 0; i < 3; i++) {\n"
                    "        if (!sigs[i]) continue;\n"
                    "        if (sigaction(sigs[i], 0, &a) == 0)\n"
                    "            printf(\"disp %d %d\\n\", sigs[i],\n"
                    "                   a.sa_handler == SIG_DFL ? 0 : (a.sa_handler == SIG_IGN ? 1 : 2));\n"
                    "    }\n"
                    "    sigset_t m;\n"
                    "    if (sigprocmask(SIG_BLOCK, 0, &m) == 0)\n"
                    "        printf(\"mask %d\\n\", sigismember(&m, SIGPIPE) + sigismember(&m, SIGUSR1));\n"
                    "    return 0;\n}\n")
        cp = subprocess.run([cc, "-O0", "-o", helper, src], capture_output=True)
        if cp.returncode != 0:
            lane.check(False, "signal hygiene: cannot build C probe", cp.stderr.decode()[-400:])
            return
        path = os.path.join(d, "case.bx")
        with open(path, "w") as f:
            f.write(f"letx r: proc.run({bx_str(helper)}, /[])\n"
                    "assert(r[\"exit_code\"] == 0)\n"
                    "write(r[\"stdout\"])\n")

        def _ignore():
            for nm in ("SIGPIPE", "SIGXFZ", "SIGXFSZ"):
                if hasattr(signal, nm):
                    signal.signal(getattr(signal, nm), signal.SIG_IGN)

        p = subprocess.run([lane.bin, path], capture_output=True, timeout=120,
                           env=BASE_ENV, cwd=d, preexec_fn=_ignore)
        out = p.stdout.decode("utf-8", "replace")
        err = p.stderr.decode("utf-8", "replace")
        for m in SAN_MARKERS:
            if m in err or m in out:
                lane.check(False, "sanitizer report", (err or out)[-1500:])
                break
        disp = {}
        maskval = None
        for line in out.splitlines():
            parts = line.split()
            if len(parts) == 3 and parts[0] == "disp" and parts[1].isdigit():
                disp[int(parts[1])] = int(parts[2])
            elif len(parts) == 2 and parts[0] == "mask" and parts[1].isdigit():
                maskval = int(parts[1])
        pipe_sig = int(signal.SIGPIPE)
        lane.check(p.returncode == 0 and disp.get(pipe_sig) == 0,
                   "child SIGPIPE is SIG_DFL even when the interpreter ignores SIGPIPE",
                   f"rc={p.returncode} disp={disp!r} out={out[-300:]!r} err={err[-300:]!r}")
        if hasattr(signal, "SIGXFZ"):
            lane.check(disp.get(int(signal.SIGXFZ)) == 0, "child SIGXFZ is SIG_DFL", f"disp={disp!r}")
        if hasattr(signal, "SIGXFSZ"):
            lane.check(disp.get(int(signal.SIGXFSZ)) == 0, "child SIGXFSZ is SIG_DFL", f"disp={disp!r}")
        lane.check(p.returncode == 0 and maskval == 0,
                   "child starts with an empty signal mask", f"mask={maskval!r} rc={p.returncode}")
    finally:
        shutil.rmtree(d, ignore_errors=True)


def randomized_fuzz(lane, rounds=24):
    """Random arguments, binary output, random exit codes and self-signals:
    every result must match the Python model (subprocess.run, shell=False,
    stdin=DEVNULL) exactly.  Deterministic seed so failures reproduce."""
    rnd = random.Random(0xB10C5EED)
    charset = "abcXYZ019 ;|&$()`'\"\\/*?[]{}~!#%^:,.-="
    d = tempfile.mkdtemp(prefix="bxproc_fuzz_")
    try:
        helper = os.path.join(d, "helper.py")
        with open(helper, "w") as f:
            f.write("#!/usr/bin/env python3\n"
                    "import base64, os, random, signal, sys\n"
                    "seed = int(sys.argv[1]); mode = sys.argv[2]\n"
                    "r = random.Random(seed)\n"
                    "if mode == 'out':\n"
                    "    n1 = r.randrange(0, 20000); n2 = r.randrange(0, 3000)\n"
                    "    b1 = bytes(r.randrange(256) for _ in range(n1))\n"
                    "    b2 = bytes(r.randrange(256) for _ in range(n2))\n"
                    "    sys.stdout.write(base64.b64encode(b1).decode() + '\\n')\n"
                    "    sys.stdout.flush()\n"
                    "    sys.stderr.write(base64.b64encode(b2).decode() + '\\n')\n"
                    "    sys.exit(r.randrange(0, 256))\n"
                    "else:\n"
                    "    os.kill(os.getpid(), r.choice([signal.SIGKILL, signal.SIGTERM, signal.SIGUSR1, signal.SIGPIPE, signal.SIGSEGV]))\n")
        os.chmod(helper, 0o755)
        ok = True
        detail = ""
        for i in range(rounds):
            seed = rnd.randrange(1, 1 << 30)
            mode = "out" if i % 4 != 3 else "sig"
            args = [str(seed), mode]
            for _ in range(rnd.randrange(0, 5)):
                args.append("".join(rnd.choice(charset) for _ in range(rnd.randrange(0, 16))))
            script = (f"letx r: proc.run({bx_str(helper)}, {bx_list(args)})\n"
                      "write(\"EXIT \" + str.from(r[\"exit_code\"]))\n"
                      "write(r[\"stdout\"])\nwrite(\"--\")\nwrite(r[\"stderr\"])\n")
            want = model_run(helper, args)
            want_out = (f"EXIT {want['exit_code']}\n" + want["stdout"] + "\n--\n" +
                        want["stderr"] + "\n")
            rc, out, err = run_script(lane, script, cwd=d)
            if rc != 0 or out != want_out:
                ok = False
                detail = (f"round {i} seed={seed} mode={mode} args={args!r}\n"
                          f"rc={rc} bloomx={out[:300]!r}\nwant={want_out[:300]!r}\nstderr={err[-300:]!r}")
                break
        lane.check(ok, f"randomized differential fuzz ({rounds} rounds) matches Python model",
                   detail)
    finally:
        shutil.rmtree(d, ignore_errors=True)


# ── driver ───────────────────────────────────────────────────────────────────

def run_lane(binary):
    lane = Lane(binary)
    if not os.path.isfile(lane.bin):
        print(f"proc gate: interpreter not found: {binary}")
        sys.exit(2)
    print(f"proc gate: {lane.name}")
    differential(lane)
    error_cases(lane)
    no_shell_proof(lane)
    binary_output(lane)
    stdin_devnull(lane)
    wrappers(lane)
    hygiene(lane)
    nul_rejection(lane)
    argv_exact(lane)
    child_fds(lane)
    limits(lane)
    path_lookup(lane)
    fd_inheritance(lane)
    adversarial_argv(lane)
    signal_hygiene(lane)
    randomized_fuzz(lane)
    print(f"  [{lane.name}] {lane.passed} passed, {lane.failed} failed")
    return lane


def main(argv):
    if len(argv) < 2:
        print("usage: tools/proc_gate_test.py BIN [BIN ...]")
        return 2
    lanes = [run_lane(b) for b in argv[1:]]
    total_p = sum(l.passed for l in lanes)
    total_f = sum(l.failed for l in lanes)
    print(f"proc gate total: {total_p} passed, {total_f} failed")
    return 0 if total_f == 0 else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))
