#!/usr/bin/env bash
# tools/run_cli_tests.sh — regression tests for the developer CLI flags.
#
# Covers --check, --debug, --profile, flag combinations and option errors.
# Each check asserts on exit status and on stdout/stderr separation.
#
# Usage: tools/run_cli_tests.sh        (BLOOMX_BIN overrides the binary path)
set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BIN="${BLOOMX_BIN:-$ROOT/bloomx}"

if [ ! -x "$BIN" ]; then
    echo "run_cli_tests: interpreter not found at $BIN (run make first)" >&2
    exit 1
fi

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

PASS=0
FAIL=0

ok() {
    PASS=$((PASS + 1))
    printf "  PASS  %s\n" "$1"
}

bad() {
    FAIL=$((FAIL + 1))
    printf "  FAIL  %s\n" "$1"
    if [ -n "${2:-}" ]; then
        printf "%s\n" "$2" | head -12 | sed 's/^/        /'
    fi
}

# check NAME COMMAND... — the command must exit 0.
check() {
    local name="$1"; shift
    if "$@" >"$TMP/out" 2>"$TMP/err"; then
        ok "$name"
    else
        bad "$name" "rc=$? stdout: $(cat "$TMP/out") stderr: $(cat "$TMP/err")"
    fi
}

# check_fail NAME COMMAND... — the command must exit non-zero.
check_fail() {
    local name="$1"; shift
    if "$@" >"$TMP/out" 2>"$TMP/err"; then
        bad "$name" "expected non-zero exit"
    else
        ok "$name"
    fi
}

out_has()   { grep -q -- "$1" "$TMP/out"; }
err_has()   { grep -q -- "$1" "$TMP/err"; }
out_lacks() { ! grep -q -- "$1" "$TMP/out"; }
err_lacks() { ! grep -q -- "$1" "$TMP/err"; }

# ── Fixtures ────────────────────────────────────────────────────────────────
cat >"$TMP/good.bx" <<'BX'
func add(a, b): [
    <~ a + b
]
write(add(2, 3))
BX

cat >"$TMP/run_marker.bx" <<'BX'
write("EXECUTED")
BX

cat >"$TMP/compile_err.bx" <<'BX'
write("EXECUTED")
str.nope("x")
BX

cat >"$TMP/syntax_err.bx" <<'BX'
x = [1, 2
BX

cat >"$TMP/runtime_err.bx" <<'BX'
func boom(x): [
    <~ x / 0
]
write(boom(1))
BX

cat >"$TMP/loop.bx" <<'BX'
func work(n): [
    letx s: 0
    letx i: 0
    cycle while i <| n: [
        s = s + i
        i = i + 1
    ]
    <~ s
]
write(work(200))
BX

# Shape decline: item 9b inlines a pure user-function call in the loop body,
# but a string-returning callee can be neither inlined nor natively called
# (item 9c M4: a callee reading a global is now a native call with captured
# scalars), so the loop declines and falls back to the VM while the callee is
# named as a shape decline at its definition.
cat >"$TMP/decline_shape.bx" <<'BX'
letx i: 0
letx t: 0
func dbl(x) -> str: [ <~ "v" + str(x) ]
cycle while i <| 5: [
    letx tmp: dbl(i)
    t = t + 1
    i = i + 1
]
write(str(t))
BX

# Loop-body `letx` (JIT loop-body item 4): now a native loop, no decline.
cat >"$TMP/loop_letx.bx" <<'BX'
letx i: 0
letx t: 0
cycle while i <| 5: [
    letx tmp: i * 2
    t = t + tmp
    i = i + 1
]
write(str(t))
BX

cat >"$TMP/decline_vtype.bx" <<'BX'
letx x: true
letx i: 0
cycle while i <| 2: [
    if x: [ i = i + 1 ]
]
write(str(i))
BX

cat >"$TMP/decline_spec.bx" <<'BX'
letx f: 1.5
letx i: 0
letx caught: ""
try: [
    cycle while i <| 2: [
        f = f % 2.0
        i = i + 1
    ]
] catch e: [
    caught = e
]
write(caught)
BX

cat >"$TMP/args.bx" <<'BX'
write(sys.args())
BX

# Declare-before-use: several undeclared uses in one file.  Every occurrence
# must be reported and none of the program may run.
cat >"$TMP/undeclared_many.bx" <<'BX'
write("EXECUTED")
write(x + 1)
letx y: 2
y = z
func f(): [ <~ w ]
BX

# An undeclared name inside eval is a catchable compile error at runtime.
cat >"$TMP/eval_caught.bx" <<'BX'
letx caught: 0
try: [ eval("eval_never = 1") ] catch e: [ caught = caught + 1 ]
assert(caught == 1)
write("eval-caught-ok")
BX

# ── --check ─────────────────────────────────────────────────────────────────
if "$BIN" --check "$TMP/good.bx" >"$TMP/out" 2>"$TMP/err" \
   && [ "$(cat "$TMP/out")" = "$TMP/good.bx: ok" ] && err_lacks "error\[E"; then
    ok "--check accepts a valid script and reports '<file>: ok'"
else
    bad "--check valid script" "stdout: $(cat "$TMP/out") stderr: $(cat "$TMP/err")"
fi

"$BIN" --check "$TMP/run_marker.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_lacks "EXECUTED" && out_has ": ok"; then
    ok "--check does not execute the script"
else
    bad "--check no execution" "rc=$rc stdout: $(cat "$TMP/out")"
fi

"$BIN" --check "$TMP/compile_err.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -ne 0 ] && [ ! -s "$TMP/out" ] && err_has "unknown builtin"; then
    ok "--check reports a compile error and exits non-zero"
else
    bad "--check compile error" "rc=$rc stdout: $(cat "$TMP/out") stderr: $(head -3 "$TMP/err")"
fi

check_fail "--check reports a syntax error" "$BIN" --check "$TMP/syntax_err.bx"
if [ -s "$TMP/out" ] && out_has "EXECUTED"; then
    bad "--check syntax error prints no ok/execution" "$(cat "$TMP/out")"
else
    ok "--check syntax error prints no ok line"
fi

check_fail "--check with -e is rejected" "$BIN" --check -e 'write(1)'
if err_has "does not apply to -e"; then
    ok "--check -e error message"
else
    bad "--check -e error message" "$(cat "$TMP/err")"
fi

check_fail "--check with no script is rejected" "$BIN" --check
check_fail "--debug with no script is rejected" "$BIN" --debug
check_fail "--profile with no script is rejected" "$BIN" --profile

# ── --debug ─────────────────────────────────────────────────────────────────
"$BIN" --debug "$TMP/good.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^5$" && out_lacks "===" && out_lacks "CONST" \
   && err_has "=== $TMP/good.bx ===" && err_has "CONST" && err_has "CALL" \
   && err_has "RETURN"; then
    ok "--debug dumps bytecode to stderr and runs the script"
else
    bad "--debug dump" "rc=$rc stdout: $(cat "$TMP/out") stderr: $(head -8 "$TMP/err")"
fi

if err_has ":: add"; then
    ok "--debug includes nested function chunks"
else
    bad "--debug nested function chunk" "$(head -20 "$TMP/err")"
fi

"$BIN" --debug -e 'write(1 + 2)' >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^3$" && err_has "=== <eval> ==="; then
    ok "--debug works with -e and labels the chunk <eval>"
else
    bad "--debug -e" "rc=$rc stdout: $(cat "$TMP/out") stderr: $(head -8 "$TMP/err")"
fi

"$BIN" -d "$TMP/good.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^5$" && err_has "=== $TMP/good.bx ===" && err_has "CONST"; then
    ok "-d is an alias for --debug"
else
    bad "-d alias" "rc=$rc stdout: $(cat "$TMP/out") stderr: $(head -5 "$TMP/err")"
fi

# ── --profile ───────────────────────────────────────────────────────────────
"$BIN" --profile "$TMP/loop.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^19900$" && out_lacks "profile" \
   && err_has "=== profile ===" && err_has "opcodes executed:" \
   && err_has "opcodes" && err_has "functions" && err_has "work"; then
    ok "--profile writes the report to stderr and keeps stdout clean"
else
    bad "--profile report" "rc=$rc stdout: $(cat "$TMP/out") stderr: $(head -15 "$TMP/err")"
fi

if grep -Eq "opcodes executed: [1-9][0-9]*" "$TMP/err" \
   && grep -Eq "^  (GET|CONST|ADD|CALL|RETURN) +[1-9][0-9]*" "$TMP/err" \
   && grep -Eq "^  work +[1-9][0-9]* " "$TMP/err"; then
    ok "--profile reports non-zero opcode and function counts"
else
    bad "--profile counts" "$(head -25 "$TMP/err")"
fi

# item 9c (M3): `work`'s body contains the loop and now compiles as one
# native function body; every loop and expression site ran native, so those
# kinds must not appear in the profile's decline list.
if ! grep -Eq "^  (loop|expr) +[0-9]+:[0-9]+ " "$TMP/err"; then
    ok "--profile shows no loop/expr declines when every loop and expression site ran native"
else
    bad "--profile spurious loop/expr declines" "$(grep -A8 'jit declines' "$TMP/err")"
fi

"$BIN" --profile "$TMP/decline_shape.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^5$" && err_has "jit declines" \
   && grep -Eq "^  loop +[0-9]+:[0-9]+ +1 +(shape|spec-declined) x1" "$TMP/err" \
   && grep -Eq "^  func +3:[0-9]+ +5 +spec-declined x5" "$TMP/err" \
   && grep -Eq "^  expr +3:[0-9]+ +1 +shape x1" "$TMP/err"; then
    ok "--profile lists a declined loop and its string-returning callee with reasons"
else
    bad "--profile shape decline" "rc=$rc stderr: $(grep -A6 'jit declines' "$TMP/err")"
fi

"$BIN" --profile "$TMP/loop_letx.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^20$" && err_lacks "jit declines"; then
    ok "--profile: loop-body letx runs native (no jit declines)"
else
    bad "loop-body letx native" "rc=$rc stderr: $(grep -A6 'jit declines' "$TMP/err")"
fi

"$BIN" --profile "$TMP/decline_vtype.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^2$" \
   && grep -Eq "^  loop +[0-9]+:[0-9]+ +1 +value-type x1" "$TMP/err"; then
    ok "--profile lists a runtime value-type decline"
else
    bad "--profile value-type decline" "rc=$rc stderr: $(grep -A6 'jit declines' "$TMP/err")"
fi

"$BIN" --profile "$TMP/decline_spec.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "requires integers" \
   && grep -Eq "^  loop +[0-9]+:[0-9]+ +1 +spec-declined x1" "$TMP/err"; then
    ok "--profile lists a spec-declined loop (float %%)"
else
    bad "--profile spec decline" "rc=$rc stderr: $(grep -A6 'jit declines' "$TMP/err")"
fi

"$BIN" --profile "$TMP/runtime_err.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -ne 0 ] && err_has "=== profile ===" && err_has "opcodes executed:"; then
    ok "--profile still prints a report when the script fails at runtime"
else
    bad "--profile on runtime error" "rc=$rc stderr: $(tail -12 "$TMP/err")"
fi

# ── Combined flags and argument handling ────────────────────────────────────
"$BIN" --debug --profile "$TMP/loop.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^19900$" && err_has "=== $TMP/loop.bx ===" \
   && err_has "=== profile ==="; then
    ok "--debug --profile can be combined"
else
    bad "--debug --profile" "rc=$rc stdout: $(cat "$TMP/out") stderr: $(head -15 "$TMP/err")"
fi

"$BIN" --profile --check "$TMP/loop.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has ": ok" && out_lacks "19900" && err_lacks "profile"; then
    ok "--profile --check compiles only and prints no profile"
else
    bad "--profile --check" "rc=$rc stdout: $(cat "$TMP/out") stderr: $(cat "$TMP/err")"
fi

"$BIN" "$TMP/args.bx" --debug --profile >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has -- "--debug" && out_has -- "--profile" \
   && err_lacks "=== profile ===" && err_lacks "CONST"; then
    ok "flags after the script path are passed to the script, not consumed"
else
    bad "flags after script path" "rc=$rc stdout: $(cat "$TMP/out") stderr: $(head -5 "$TMP/err")"
fi

# ── Existing option behaviour ───────────────────────────────────────────────
check "--version exits 0" "$BIN" --version
if out_has "BloomX"; then ok "--version prints version"; else bad "--version output" "$(cat "$TMP/out")"; fi

check "--help exits 0" "$BIN" --help
if out_has -- "--debug" && out_has -- "--check" && out_has -- "--profile"; then
    ok "--help documents the developer flags"
else
    bad "--help flags" "$(cat "$TMP/out")"
fi

check_fail "unknown option exits non-zero" "$BIN" --definitely-not-a-flag
if err_has "unknown option"; then ok "unknown option message preserved"; else bad "unknown option message" "$(cat "$TMP/err")"; fi

check_fail "-e without an expression exits non-zero" "$BIN" -e
check "-e evaluates code" "$BIN" -e 'write(40 + 2)'
if out_has "^42$"; then ok "-e output"; else bad "-e output" "$(cat "$TMP/out")"; fi

# ── Declare-before-use ──────────────────────────────────────────────────────
"$BIN" "$TMP/undeclared_many.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
n_errs=$(grep -c "undeclared variable" "$TMP/err" || true)
if [ $rc -ne 0 ] && out_lacks "EXECUTED" \
   && err_has "undeclared variable 'x'" && err_has "undeclared variable 'z'" \
   && err_has "undeclared variable 'w'" && [ "$n_errs" -eq 3 ]; then
    ok "undeclared names: every use is reported and nothing runs"
else
    bad "undeclared names reporting" "rc=$rc count=$n_errs stdout: $(cat "$TMP/out") stderr: $(sed 's/\x1b\[[0-9;]*m//g' "$TMP/err" | grep 'undeclared' )"
fi

if err_has "compiler:2:1" && err_has "compiler:4:1" && err_has "compiler:5:1"; then
    ok "undeclared names report each source line"
else
    bad "undeclared names line numbers" "$(sed 's/\x1b\[[0-9;]*m//g' "$TMP/err" | grep -- '-->')"
fi

"$BIN" --check "$TMP/undeclared_many.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -ne 0 ] && [ ! -s "$TMP/out" ] && err_has "undeclared variable 'x'"; then
    ok "--check rejects undeclared names"
else
    bad "--check undeclared names" "rc=$rc stdout: $(cat "$TMP/out")"
fi

"$BIN" "$TMP/eval_caught.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^eval-caught-ok$"; then
    ok "undeclared name inside eval is a catchable error"
else
    bad "eval undeclared catchable" "rc=$rc stdout: $(cat "$TMP/out") stderr: $(head -5 "$TMP/err")"
fi

# ── nested eval: native stack headroom guard ────────────────────────────────
# Each eval level recurses through vm_run + parser + compiler C frames.  With
# a small C stack (or a debug/ASan build) the 256-level cap cannot be reached
# without overflowing the native stack, so OP_EVAL checks the remaining stack
# and raises the same catchable E200 early.  Under a 4 MB stack the depth-300
# repro must be a clean, catchable error (never SIGSEGV) and unwind cleanly.
cat > "$TMP/eval_deep.bx" <<'BX'
func ed(n: int) -> int: [
    if n <= 0: [ <~ eval("40 + 2") ]
    <~ eval("ed(" + str(n - 1) + ")")
]
letx msg: ""
try: [ ed(300) ] catch e: [ msg = e ]
write("caught", str.has(msg, "too deep"))
write("after", ed(5))
BX
( ulimit -s 4096; "$BIN" "$TMP/eval_deep.bx" ) >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^caught true$" && out_has "^after 42$"; then
    ok "nested eval under a 4 MB stack: catchable E200, unwinds cleanly"
else
    bad "eval stack guard (catchable)" "rc=$rc stdout: $(cat "$TMP/out") stderr: $(head -5 "$TMP/err")"
fi

cat > "$TMP/eval_deep_uncaught.bx" <<'BX'
func ed(n: int) -> int: [
    if n <= 0: [ <~ eval("40 + 2") ]
    <~ eval("ed(" + str(n - 1) + ")")
]
write(ed(300))
BX
( ulimit -s 4096; "$BIN" "$TMP/eval_deep_uncaught.bx" ) >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 1 ] && err_has "eval nesting too deep" && err_lacks "SIGSEGV"; then
    ok "nested eval under a 4 MB stack: uncaught E200 exits 1 (no crash)"
else
    bad "eval stack guard (uncaught)" "rc=$rc stderr: $(head -5 "$TMP/err")"
fi

# Depth cap and stack behaviour.  With 16 MB of stack, depth 255 runs and
# depth 300 hits the max-256 cap.  The release vm_run() frame is ~43 KB per
# nested eval (per-handler error buffers that the computed-goto dispatch
# keeps in separate slots), so on the default 8 MB stack the native-stack
# headroom guard fires first: a catchable E200, never a crash.  Both limits
# are asserted; see docs/dev/testing.md "Nested eval stack budget".
cat > "$TMP/eval_depth255.bx" <<'BX'
func ed(n: int) -> int: [
    if n <= 0: [ <~ eval("40 + 2") ]
    <~ eval("ed(" + str(n - 1) + ")")
]
write(ed(255))
BX
( ulimit -s 16384; "$BIN" "$TMP/eval_depth255.bx" ) >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^42$"; then
    ok "nested eval depth 255 runs with a 16 MB stack"
else
    bad "eval depth 255 (16 MB stack)" "rc=$rc stdout: $(cat "$TMP/out") stderr: $(head -5 "$TMP/err")"
fi

( ulimit -s 16384; "$BIN" "$TMP/eval_deep_uncaught.bx" ) >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 1 ] && err_has "eval nesting too deep: max 256"; then
    ok "nested eval depth 300 with a 16 MB stack: E200 max 256"
else
    bad "eval depth 300 (16 MB stack)" "rc=$rc stderr: $(head -5 "$TMP/err")"
fi

"$BIN" "$TMP/eval_depth255.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 1 ] && err_has "eval nesting too deep" && err_lacks "SIGSEGV"; then
    ok "nested eval depth 255 on the default 8 MB stack: catchable E200, no crash"
else
    bad "eval depth 255 default stack" "rc=$rc stdout: $(cat "$TMP/out") stderr: $(head -5 "$TMP/err")"
fi

# ── exit() built-in (alias for </>) ─────────────────────────────────────────
"$BIN" -e 'write("before")
exit(7)
write("after")' >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 7 ] && [ "$(cat "$TMP/out")" = "before" ]; then
    ok "exit(7) stops execution and returns status 7"
else
    bad "exit(7)" "rc=$rc stdout: $(cat "$TMP/out") stderr: $(cat "$TMP/err")"
fi

"$BIN" -e 'exit()' >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && [ ! -s "$TMP/out" ]; then
    ok "exit() exits with status 0"
else
    bad "exit()" "rc=$rc stdout: $(cat "$TMP/out")"
fi

"$BIN" -e '</> ' >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ]; then
    ok "</> still exits with status 0"
else
    bad "</>" "rc=$rc stderr: $(head -3 "$TMP/err")"
fi

"$BIN" -e 'exit("nope")' >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -ne 0 ] && err_has "exit code must be an integer"; then
    ok "exit() rejects a non-integer code"
else
    bad "exit() non-int" "rc=$rc stderr: $(head -3 "$TMP/err")"
fi

"$BIN" -e 'write("EXECUTED")
exit(1, 2)' >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -ne 0 ] && out_lacks "EXECUTED" && err_has "at most 1 argument"; then
    ok "exit() rejects extra arguments at compile time"
else
    bad "exit() arity" "rc=$rc stdout: $(cat "$TMP/out") stderr: $(head -3 "$TMP/err")"
fi

# ── exit in a JIT-compiled loop (JIT loop-body item 5) ──────────────────────
cat > "$TMP/exit_loop.bx" <<'BX'
letx i: 0
letx s: 0
write("before")
cycle while i <| 100: [
    s = s + i
    i = i + 1
    if i == 5: [ exit(7) ]
]
write("after")
BX
"$BIN" "$TMP/exit_loop.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 7 ] && [ "$(cat "$TMP/out")" = "before" ]; then
    ok "exit(7) in a loop stops with status 7 and flushes earlier output"
else
    bad "loop exit(7)" "rc=$rc stdout: $(cat "$TMP/out") stderr: $(cat "$TMP/err")"
fi

BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/exit_loop.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 7 ] && grep -q "loop-jit: entries=1 native=1 errors=0 fallback=0 compiled=1" "$TMP/err"; then
    ok "loop exit(7) ran natively (stats invariant entries = native + errors + fallback)"
else
    bad "loop exit(7) native stats" "rc=$rc stderr: $(cat "$TMP/err")"
fi

cat > "$TMP/exit_loop_forms.bx" <<'BX'
letx i: 0
cycle while i <| 50: [
    i = i + 1
    if i == 3: [ </> ]
]
write("after")
BX
"$BIN" "$TMP/exit_loop_forms.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && [ ! -s "$TMP/out" ]; then
    ok "</> in a loop exits with status 0"
else
    bad "loop </>" "rc=$rc stdout: $(cat "$TMP/out") stderr: $(head -3 "$TMP/err")"
fi

cat > "$TMP/exit_loop_empty.bx" <<'BX'
letx i: 0
cycle while i <| 50: [
    i = i + 1
    if i == 3: [ exit() ]
]
write("after")
BX
"$BIN" "$TMP/exit_loop_empty.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && [ ! -s "$TMP/out" ]; then
    ok "exit() in a loop exits with status 0"
else
    bad "loop exit()" "rc=$rc stdout: $(cat "$TMP/out") stderr: $(head -3 "$TMP/err")"
fi

cat > "$TMP/exit_loop_try.bx" <<'BX'
letx i: 0
try: [
    cycle while i <| 50: [
        i = i + 1
        if i == 4: [ exit(7) ]
    ]
] catch e: [
    write("caught")
]
write("after")
BX
"$BIN" "$TMP/exit_loop_try.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 7 ] && out_lacks "caught" && out_lacks "after"; then
    ok "exit in a loop is not catchable by try/catch"
else
    bad "loop exit not catchable" "rc=$rc stdout: $(cat "$TMP/out") stderr: $(head -3 "$TMP/err")"
fi

cat > "$TMP/exit_loop_nonint.bx" <<'BX'
letx i: 0
cycle while i <| 5: [
    i = i + 1
    exit(1.5)
]
BX
"$BIN" "$TMP/exit_loop_nonint.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 1 ] && err_has "exit code must be an integer" && err_has "runtime:4:5"; then
    ok "loop exit with non-int code declines and reports the VM line/column"
else
    bad "loop exit non-int" "rc=$rc stderr: $(sed 's/\x1b\[[0-9;]*m//g' "$TMP/err" | head -3)"
fi

cat > "$TMP/exit_loop_div.bx" <<'BX'
letx i: 0
letx z: 0
cycle while i <| 5: [
    i = i + 1
    exit(10 / z)
]
BX
"$BIN" "$TMP/exit_loop_div.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 1 ] && err_has "division by zero" && err_has "runtime:5:13"; then
    ok "loop exit code expression raises its own error first"
else
    bad "loop exit div-by-zero" "rc=$rc stderr: $(sed 's/\x1b\[[0-9;]*m//g' "$TMP/err" | head -3)"
fi

cat > "$TMP/exit_loop_dead.bx" <<'BX'
letx i: 0
letx s: 0
cycle while i <| 5: [
    s = s + i
    i = i + 1
    if i == 99: [ exit(3) ]
]
write(s)
BX
"$BIN" --profile "$TMP/exit_loop_dead.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^10$" && err_lacks "jit declines"; then
    ok "--profile: a dead-branch exit loop runs native (no jit declines)"
else
    bad "loop exit dead branch native" "rc=$rc stderr: $(grep -A6 'jit declines' "$TMP/err")"
fi

# ── switch/case in a JIT-compiled loop (JIT loop-body item 6) ───────────────
cat > "$TMP/sw_loop.bx" <<'BX'
letx i: 0
letx s: 0
cycle while i <| 100: [
    switch i % 3: [
        case 0: [ s = s + 1 ]
        case 1: [ s = s + 2 ]
        else: [ s = s + 3 ]
    ]
    i = i + 1
]
write(s)
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/sw_loop.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^199$" && grep -q "loop-jit: entries=1 native=1 errors=0 fallback=0 compiled=1" "$TMP/err"; then
    ok "switch in a loop runs natively (stats invariant holds)"
else
    bad "loop switch native stats" "rc=$rc out: $(cat "$TMP/out") stderr: $(cat "$TMP/err")"
fi

"$BIN" --profile "$TMP/sw_loop.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && err_lacks "jit declines"; then
    ok "--profile: a switch loop has no jit declines"
else
    bad "loop switch profile" "rc=$rc stderr: $(grep -A6 'jit declines' "$TMP/err")"
fi

cat > "$TMP/sw_loop_types.bx" <<'BX'
letx i: 0
letx f: 0.0
letx s: 0
cycle while i <| 8: [
    f = f + 0.5
    switch i: [
        case 2.0: [ s = s + 100 ]
        case 3: [ s = s + 10 ]
        case 5.5: [ s = s + 1 ]
        else: [ s = s + 1000 ]
    ]
    switch f: [
        case 0.5: [ s = s + 1 ]
        case 1: [ s = s + 10 ]
        case 2.0: [ s = s + 100 ]
        else: [ s = s + 1000 ]
    ]
    i = i + 1
]
write(s)
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/sw_loop_types.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^11221$" && grep -q "loop-jit: entries=1 native=1 errors=0 fallback=0 compiled=1" "$TMP/err"; then
    ok "int/float switch subjects and cases run natively with exact values"
else
    bad "loop switch int/float" "rc=$rc out: $(cat "$TMP/out") stderr: $(cat "$TMP/err")"
fi

cat > "$TMP/sw_loop_boolmix.bx" <<'BX'
letx i: 0
letx s: 0
cycle while i <| 6: [
    switch i % 2 == 0: [
        case 1: [ s = s + 1 ]
        case 0.0: [ s = s + 10 ]
        else: [ s = s + 100 ]
    ]
    i = i + 1
]
write(s)
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/sw_loop_boolmix.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^600$" && grep -q "loop-jit: entries=1 native=0 errors=0 fallback=1 compiled=0" "$TMP/err"; then
    ok "bool subject vs numeric case declines to the VM (never equal, no error)"
else
    bad "loop switch bool/numeric fallback" "rc=$rc out: $(cat "$TMP/out") stderr: $(cat "$TMP/err")"
fi

cat > "$TMP/sw_loop_str.bx" <<'BX'
letx i: 0
letx s: 0
cycle while i <| 6: [
    switch i: [
        case "a": [ s = s + 1 ]
        case 3: [ s = s + 10 ]
        else: [ s = s + 100 ]
    ]
    i = i + 1
]
write(s)
BX
"$BIN" "$TMP/sw_loop_str.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^510$" && [ ! -s "$TMP/err" ]; then
    ok "string case against an int subject falls back and never errors"
else
    bad "loop switch string case" "rc=$rc out: $(cat "$TMP/out") stderr: $(head -3 "$TMP/err")"
fi

cat > "$TMP/sw_loop_suberr.bx" <<'BX'
letx i: 0
cycle while i <| 6: [
    switch 10 / (i - 2): [
        case 10: [ write("x") ]
    ]
    i = i + 1
]
BX
"$BIN" "$TMP/sw_loop_suberr.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 1 ] && err_has "division by zero" && err_has "runtime:3:15"; then
    ok "switch subject error in a native loop reports the VM line/column"
else
    bad "loop switch subject error" "rc=$rc stderr: $(sed 's/\x1b\[[0-9;]*m//g' "$TMP/err" | head -3)"
fi

cat > "$TMP/sw_loop_caseerr.bx" <<'BX'
letx i: 0
letx s: 0
letx z: 0
cycle while i <| 6: [
    switch i: [
        case 2: [ s = s + 1 ]
        case 10 / z: [ s = s + 100 ]
    ]
    i = i + 1
]
write(s)
BX
"$BIN" "$TMP/sw_loop_caseerr.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 1 ] && err_has "division by zero" && err_has "runtime:7:17"; then
    ok "switch case error in a native loop reports the VM line/column"
else
    bad "loop switch case error" "rc=$rc stderr: $(sed 's/\x1b\[[0-9;]*m//g' "$TMP/err" | head -3)"
fi

cat > "$TMP/sw_loop_ctrl.bx" <<'BX'
letx i: 0
letx s: 0
cycle while i <| 10: [
    i = i + 1
    switch i: [
        case 1: [ s = s + 1 ]
        case 3: [ break ]
        case 5: [ s = s + 100 ]
        else: [ s = s + 10 ]
    ]
    s = s + 1000
]
write(s, i)
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/sw_loop_ctrl.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^2011 3$" && grep -q "loop-jit: entries=1 native=1 errors=0 fallback=0 compiled=1" "$TMP/err"; then
    ok "break in a switch case inside a native loop behaves like the VM"
else
    bad "loop switch break" "rc=$rc out: $(cat "$TMP/out") stderr: $(cat "$TMP/err")"
fi

cat > "$TMP/sw_loop_cont.bx" <<'BX'
letx i: 0
letx s: 0
cycle while i <| 8: [
    i = i + 1
    switch i % 2: [
        case 0: [ continue ]
        else: [ s = s + i ]
    ]
    s = s + 100
]
write(s, i)
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/sw_loop_cont.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^416 8$" && grep -q "loop-jit: entries=1 native=1 errors=0 fallback=0 compiled=1" "$TMP/err"; then
    ok "continue in a switch case inside a native loop behaves like the VM"
else
    bad "loop switch continue" "rc=$rc out: $(cat "$TMP/out") stderr: $(cat "$TMP/err")"
fi

# ── `cycle N` (trip-count loops) in JIT-compiled loops (JIT loop-body item 8a) ──
cat > "$TMP/tm_loop.bx" <<'BX'
letx s: 0
cycle 100: [
    s = s + 2
]
write(s)
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/tm_loop.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^200$" && grep -q "loop-jit: entries=1 native=1 errors=0 fallback=0 compiled=1" "$TMP/err"; then
    ok "cycle N runs natively (stats invariant holds)"
else
    bad "loop times native stats" "rc=$rc out: $(cat "$TMP/out") stderr: $(cat "$TMP/err")"
fi

"$BIN" --profile "$TMP/tm_loop.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && err_lacks "jit declines"; then
    ok "--profile: a cycle N loop has no jit declines"
else
    bad "loop times profile" "rc=$rc stderr: $(grep -A6 'jit declines' "$TMP/err")"
fi

cat > "$TMP/tm_loop_float.bx" <<'BX'
letx a: 0
cycle 2.5: [
    a = a + 1
]
letx b: 0
cycle 0.5: [
    b = b + 1
]
letx c: 0
cycle 0.0: [
    c = c + 1
]
letx d: 0
letx g: 0.0
g = (1.0e308 * 10.0) - (1.0e308 * 10.0)
cycle g: [
    d = d + 1
]
write(a, b, c, d)
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/tm_loop_float.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^3 1 0 0$" && grep -q "loop-jit: entries=4 native=4 errors=0 fallback=0 compiled=4" "$TMP/err"; then
    ok "float cycle N counts run natively: ceil(N) for positive, zero for 0 / NaN"
else
    bad "loop times float" "rc=$rc out: $(cat "$TMP/out") stderr: $(cat "$TMP/err")"
fi

cat > "$TMP/tm_loop_once.bx" <<'BX'
letx n: 3
letx it: 0
cycle n: [
    it = it + 1
    n = 100
]
write(it, n)
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/tm_loop_once.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^3 100$" && grep -q "loop-jit: entries=1 native=1 errors=0 fallback=0 compiled=1" "$TMP/err"; then
    ok "cycle N count is evaluated once; mutating it in the body keeps the trip count"
else
    bad "loop times once" "rc=$rc out: $(cat "$TMP/out") stderr: $(cat "$TMP/err")"
fi

cat > "$TMP/tm_loop_ctrl.bx" <<'BX'
letx k: 0
cycle 5: [
    k = k + 1
    if k == 3: [ continue ]
    k = k + 10
]
write("cont", k)
letx j: 0
cycle 10: [
    j = j + 1
    if j == 4: [ break ]
]
write("brk", j)
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/tm_loop_ctrl.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^cont 55$" && out_has "^brk 4$" && grep -q "loop-jit: entries=2 native=2 errors=0 fallback=0 compiled=2" "$TMP/err"; then
    ok "continue passes through the counter decrement; break exits (native)"
else
    bad "loop times continue/break" "rc=$rc out: $(cat "$TMP/out") stderr: $(cat "$TMP/err")"
fi

# Regression: nested loops that both use break/continue.  The bytecode
# compiler keeps one flat break/continue jump list; an inner loop must not
# clobber the outer loop's pending jumps.
cat > "$TMP/nested_break.bx" <<'BX'
letx n: 0
cycle 4: [
    letx i: 0
    cycle 3: [
        i = i + 1
        if i == 2: [ break ]
    ]
    n = n + i
    if n >= 5: [ break ]
]
write("n", n)
letx c: 0
letx d: 0
cycle 3: [
    cycle 4: [
        d = d + 1
        if d == 2: [ break ]
    ]
    if c == 1: [ continue ]
    c = c + 1
]
write("c", c)
write("d", d)
BX
"$BIN" "$TMP/nested_break.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^n 6$" && out_has "^c 1$" && out_has "^d 10$" && [ ! -s "$TMP/err" ]; then
    ok "nested loops keep their own break/continue targets"
else
    bad "nested loop break/continue" "rc=$rc out: $(cat "$TMP/out") stderr: $(cat "$TMP/err")"
fi

cat > "$TMP/tm_loop_bool.bx" <<'BX'
letx k: 0
cycle true: [ k = k + 1 ]
write(k)
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/tm_loop_bool.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 1 ] && err_has "runtime:2:1" && err_has "type mismatch in binary operation" && grep -q "loop-jit: entries=1 native=0 errors=0 fallback=1 compiled=0" "$TMP/err"; then
    ok "bool cycle N declines to the VM: type mismatch at the cycle line and column"
else
    bad "loop times bool count" "rc=$rc stderr: $(sed 's/\x1b\[[0-9;]*m//g' "$TMP/err" | head -4)"
fi

cat > "$TMP/tm_loop_str.bx" <<'BX'
letx k: 0
cycle "3": [ k = k + 1 ]
write(k)
BX
"$BIN" "$TMP/tm_loop_str.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 1 ] && err_has "runtime:2:1" && err_has "type mismatch in binary operation"; then
    ok "string cycle N raises the VM type error at the cycle line and column"
else
    bad "loop times string count" "rc=$rc stderr: $(sed 's/\x1b\[[0-9;]*m//g' "$TMP/err" | head -4)"
fi

cat > "$TMP/tm_loop_err.bx" <<'BX'
letx k: 0
letx z: 0
cycle 10 / z: [ k = k + 1 ]
write(k)
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/tm_loop_err.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 1 ] && err_has "runtime:3:10" && err_has "division by zero" && grep -q "loop-jit: entries=1 native=0 errors=1 fallback=0 compiled=1" "$TMP/err"; then
    ok "count expression error in a native cycle N reports the VM line/column"
else
    bad "loop times count error" "rc=$rc stderr: $(sed 's/\x1b\[[0-9;]*m//g' "$TMP/err" | head -4)"
fi

cat > "$TMP/tm_loop_nested.bx" <<'BX'
letx i: 0
letx k: 0
cycle 4: [
    letx j: 0
    cycle 3: [
        j = j + 1
        k = k + 1
    ]
    i = i + 1
]
write(i, k)
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/tm_loop_nested.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^4 12$" && grep -q "loop-jit: entries=1 native=1 errors=0 fallback=0 compiled=1" "$TMP/err"; then
    ok "nested cycle N in a cycle N body: one native loop entry covers both loops"
else
    bad "loop times nested" "rc=$rc out: $(cat "$TMP/out") stderr: $(cat "$TMP/err")"
fi

cat > "$TMP/tm_loop_call.bx" <<'BX'
func cnt() -> int: [
    write("called")
    <~ 3
]
letx k: 0
cycle cnt(): [ k = k + 2 ]
write(k)
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/tm_loop_call.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && [ "$(cat "$TMP/out" | tr '\n' ' ')" = "called 6 " ] && grep -q "loop-jit: entries=1 native=0 errors=0 fallback=1 compiled=0" "$TMP/err"; then
    ok "a call as the cycle N count whose callee has side effects (write) declines at run time; the VM evaluates it once"
else
    bad "loop times call count" "rc=$rc out: $(cat "$TMP/out") stderr: $(cat "$TMP/err")"
fi

# Item 9b: a pure call as the cycle N count is inlined; the count expression is
# evaluated natively once before the first iteration and the body runs native.
cat > "$TMP/tm_loop_call_pure.bx" <<'BX'
func twice(x: int) -> int: [ <~ x * 2 ]
letx k: 0
cycle twice(2): [ k = k + 2 ]
write(k)
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/tm_loop_call_pure.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^8$" && grep -q "loop-jit: entries=1 native=1 errors=0 fallback=0 compiled=1" "$TMP/err"; then
    ok "a pure user-function call as the cycle N count is inlined and the loop runs natively"
else
    bad "loop times pure call count" "rc=$rc out: $(cat "$TMP/out") stderr: $(cat "$TMP/err")"
fi

# ── `cycle each` (list iteration) in JIT-compiled loops (JIT loop-body item 8b) ──
cat > "$TMP/ea_loop.bx" <<'BX'
letx xs: /[10, 20, 30]
letx s: 0
cycle each x in xs: [ s = s + x ]
letx t: 0
cycle each i, x in xs: [ t = t + i * 100 + x ]
write(s, t)
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/ea_loop.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^60 360$" && grep -q "loop-jit: entries=2 native=2 errors=0 fallback=0 compiled=2" "$TMP/err"; then
    ok "cycle each over an int list runs natively (single and two-variable forms)"
else
    bad "loop each native stats" "rc=$rc out: $(cat "$TMP/out") stderr: $(cat "$TMP/err")"
fi

"$BIN" --profile "$TMP/ea_loop.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && err_lacks "jit declines"; then
    ok "--profile: a cycle each loop has no jit declines"
else
    bad "loop each profile" "rc=$rc stderr: $(grep -A6 'jit declines' "$TMP/err")"
fi

cat > "$TMP/ea_loop_float.bx" <<'BX'
letx fs: /[1.5, 2.5, -0.5]
letx s: 0.0
cycle each x in fs: [ s = s + x ]
letx nf: /[(1.0e308 * 10.0) - (1.0e308 * 10.0), 1.5]
letx t: 0.0
cycle each i, x in nf: [ t = t + x + i ]
write(s, t)
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/ea_loop_float.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^3.5 -nan$" && grep -q "loop-jit: entries=2 native=2 errors=0 fallback=0 compiled=2" "$TMP/err"; then
    ok "float cycle each lists (incl. NaN) run natively"
else
    bad "loop each float" "rc=$rc out: $(cat "$TMP/out") stderr: $(cat "$TMP/err")"
fi

cat > "$TMP/ea_loop_empty.bx" <<'BX'
letx xs: /[]
letx s: 0
cycle each x in xs: [ s = s + 1 ]
write(s)
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/ea_loop_empty.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^0$" && grep -q "loop-jit: entries=1 native=0 errors=0 fallback=1 compiled=0" "$TMP/err"; then
    ok "empty-list cycle each declines to the VM and runs zero iterations"
else
    bad "loop each empty" "rc=$rc out: $(cat "$TMP/out") stderr: $(cat "$TMP/err")"
fi

cat > "$TMP/ea_loop_ctrl.bx" <<'BX'
letx xs: /[1, 2, 3, 4, 5]
letx s: 0
cycle each x in xs: [
    if x == 3: [ continue ]
    if x == 5: [ break ]
    s = s + x * 10
]
letx t: 0
cycle each i, x in xs: [
    if i % 2 == 0: [ continue ]
    if i == 4: [ break ]
    t = t + i * 100 + x
]
write(s, t)
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/ea_loop_ctrl.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^70 406$" && grep -q "loop-jit: entries=2 native=2 errors=0 fallback=0 compiled=2" "$TMP/err"; then
    ok "continue passes through the hidden index increment; break exits (native)"
else
    bad "loop each continue/break" "rc=$rc out: $(cat "$TMP/out") stderr: $(cat "$TMP/err")"
fi

cat > "$TMP/ea_loop_assign.bx" <<'BX'
letx x: 99
letx xs: /[1, 2, 3]
letx s: 0
cycle each x in xs: [
    x = x + 100
    s = s + x
]
letx t: 0
cycle each i, x in xs: [
    i = i + 10
    t = t + i + x
]
write(s, t, x)
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/ea_loop_assign.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^306 39 99$" && grep -q "loop-jit: entries=2 native=2 errors=0 fallback=0 compiled=2" "$TMP/err"; then
    ok "assigning to a loop variable in the body leaves the hidden index alone (native)"
else
    bad "loop each assign" "rc=$rc out: $(cat "$TMP/out") stderr: $(cat "$TMP/err")"
fi

cat > "$TMP/ea_loop_nonlist.bx" <<'BX'
letx n: 5
letx s: 0
cycle each x in n: [ s = s + 1 ]
write(s)
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/ea_loop_nonlist.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 1 ] && err_has "runtime:3:1" && err_has "len() requires list or str" && grep -q "loop-jit: entries=1 native=0 errors=0 fallback=1 compiled=0" "$TMP/err"; then
    ok "non-list cycle each declines to the VM: len() error at the cycle line and column"
else
    bad "loop each non-list" "rc=$rc stderr: $(sed 's/\x1b\[[0-9;]*m//g' "$TMP/err" | head -4)"
fi

cat > "$TMP/ea_loop_mixed.bx" <<'BX'
letx ml: /[1, "x", 2.5]
letx s: 0
cycle each v in ml: [ s = s + 1 ]
write(s)
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/ea_loop_mixed.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^3$" && grep -q "loop-jit: entries=1 native=0 errors=0 fallback=1 compiled=0" "$TMP/err"; then
    ok "mixed-type list declines to the VM and iterates identically"
else
    bad "loop each mixed list" "rc=$rc out: $(cat "$TMP/out") stderr: $(cat "$TMP/err")"
fi

cat > "$TMP/ea_loop_nested.bx" <<'BX'
letx xs: /[1, 2, 3]
letx ys: /[10, 20]
letx s: 0
cycle each x in xs: [
    cycle each y in ys: [ s = s + x * y ]
]
write(s)
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/ea_loop_nested.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^180$" && grep -q "loop-jit: entries=4 native=3 errors=0 fallback=1 compiled=1" "$TMP/err"; then
    ok "nested cycle each: outer falls back to the VM, inner runs natively once per outer iteration"
else
    bad "loop each nested" "rc=$rc out: $(cat "$TMP/out") stderr: $(cat "$TMP/err")"
fi

cat > "$TMP/ea_loop_literal.bx" <<'BX'
letx s: 0
cycle each x in /[4, 5, 6]: [ s = s + x ]
write(s)
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/ea_loop_literal.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^15$" && grep -q "loop-jit: entries=0 native=0 errors=0 fallback=0 compiled=0" "$TMP/err"; then
    ok "list-literal iterable declines as shape; the VM iterates it"
else
    bad "loop each literal iterable" "rc=$rc out: $(cat "$TMP/out") stderr: $(cat "$TMP/err")"
fi

cat > "$TMP/ea_loop_exit.bx" <<'BX'
letx xs: /[1, 2, 3, 4]
letx s: 0
cycle each x in xs: [
    s = s + x
    if x == 3: [ exit(7) ]
]
write("unreachable", s)
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/ea_loop_exit.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 7 ] && [ ! -s "$TMP/out" ] && grep -q "loop-jit: entries=1 native=1 errors=0 fallback=0 compiled=1" "$TMP/err"; then
    ok "exit(code) inside a native cycle each body ends the process with that code"
else
    bad "loop each exit" "rc=$rc out: $(cat "$TMP/out") stderr: $(cat "$TMP/err")"
fi

# ── JIT loop-body item 9a: numeric builtins in the native loop ──────────────
cat > "$TMP/nb_native.bx" <<'BX'
letx i: 0
letx s: 0.0
letx t: 0
cycle while i <| 3: [
    s = s + sqrt(i) + pow(2, i) + abs(-1.5)
    t = t + abs(-2) + floor(2.7) + ceil(2.1) + num.round(2.6)
    i = i + 1
]
write(str(s), t)
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/nb_native.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^13.914213562373096 30$" && grep -q "loop-jit: entries=1 native=1 errors=0 fallback=0 compiled=1" "$TMP/err"; then
    ok "numeric builtins (abs/floor/ceil/sqrt/pow/num.round) run in the native loop"
else
    bad "loop builtins native" "rc=$rc out: $(cat "$TMP/out") stderr: $(cat "$TMP/err")"
fi

cat > "$TMP/nb_alias.bx" <<'BX'
letx i: 0
letx s: 0
cycle while i <| 2: [
    s = num.abs(-3) + num.floor(2.9) + num.ceil(1.1) + num.int(num.sqrt(16)) + num.int(num.pow(2, 3)) + num.int(num.float(5))
    i = i + 1
]
write(s)
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/nb_alias.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^24$" && grep -q "loop-jit: entries=1 native=1 errors=0 fallback=0 compiled=1" "$TMP/err"; then
    ok "num.* builtin aliases (num.abs/floor/ceil/sqrt/pow, num.int/num.float) run in the native loop"
else
    bad "loop builtins aliases" "rc=$rc out: $(cat "$TMP/out") stderr: $(cat "$TMP/err")"
fi

cat > "$TMP/nb_cond.bx" <<'BX'
letx i: 0
letx n: 0
cycle while i <| 6: [
    if sqrt(i) |> 1.5: [ n = n + floor(sqrt(i)) ]
    i = i + 1
]
write(n)
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/nb_cond.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^5$" && grep -q "loop-jit: entries=1 native=1 errors=0 fallback=0 compiled=1" "$TMP/err"; then
    ok "builtins in a native loop condition (if sqrt(i) |> 1.5) run natively"
else
    bad "loop builtins condition" "rc=$rc out: $(cat "$TMP/out") stderr: $(cat "$TMP/err")"
fi

cat > "$TMP/nb_each.bx" <<'BX'
letx xs: /[1.0, 4.0, 9.0]
letx s: 0.0
cycle each v in xs: [ s = s + sqrt(v) ]
write(str(s))
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/nb_each.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^6\\.0$" && grep -q "loop-jit: entries=1 native=1 errors=0 fallback=0 compiled=1" "$TMP/err"; then
    ok "sqrt inside a native cycle each body runs natively"
else
    bad "loop builtins each" "rc=$rc out: $(cat "$TMP/out") stderr: $(cat "$TMP/err")"
fi

cat > "$TMP/nb_times.bx" <<'BX'
letx s: 0
cycle 3: [ s = s + abs(-2) + num.round(1.5) ]
write(s)
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/nb_times.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^12$" && grep -q "loop-jit: entries=1 native=1 errors=0 fallback=0 compiled=1" "$TMP/err"; then
    ok "abs and num.round inside a native cycle N body run natively"
else
    bad "loop builtins times" "rc=$rc out: $(cat "$TMP/out") stderr: $(cat "$TMP/err")"
fi

cat > "$TMP/nb_sqrt_f.bx" <<'BX'
letx x: -2.5
letx i: 0
letx y: 0.0
cycle while i <| 2: [
    y = sqrt(x) + 1.0
    i = i + 1
]
write(y)
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/nb_sqrt_f.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 1 ] && err_has "num.sqrt() requires non-negative number, got -2.5" && err_has "runtime:5:9" && grep -q "loop-jit: entries=1 native=0 errors=1 fallback=0 compiled=1" "$TMP/err"; then
    ok "negative sqrt in a native loop: exact VM message with %g value and call column"
else
    bad "loop builtins sqrt negative float" "rc=$rc stderr: $(sed 's/\x1b\[[0-9;]*m//g' "$TMP/err" | head -4)"
fi

cat > "$TMP/nb_sqrt_i.bx" <<'BX'
letx x: -9
letx i: 0
letx y: 0.0
cycle while i <| 2: [
    y = sqrt(x) + 1.0
    i = i + 1
]
write(y)
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/nb_sqrt_i.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 1 ] && err_has "num.sqrt() requires non-negative number, got -9" && grep -q "loop-jit: entries=1 native=0 errors=1 fallback=0 compiled=1" "$TMP/err" && [ ! -s "$TMP/out" ]; then
    ok "negative int sqrt in a native loop reports the converted value and no partial output"
else
    bad "loop builtins sqrt negative int" "rc=$rc out: $(cat "$TMP/out") stderr: $(sed 's/\x1b\[[0-9;]*m//g' "$TMP/err" | head -4)"
fi

cat > "$TMP/nb_bool.bx" <<'BX'
letx flag: true
letx i: 0
letx y: 0
cycle while i <| 2: [
    y = abs(flag)
    i = i + 1
]
write(y)
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/nb_bool.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 1 ] && err_has "abs() requires int or float" && err_has "runtime:5:9" && grep -q "loop-jit: entries=1 native=0 errors=0 fallback=1 compiled=0" "$TMP/err"; then
    ok "bool argument declines the loop; the VM raises abs() requires int or float at the call column"
else
    bad "loop builtins bool decline" "rc=$rc stderr: $(sed 's/\x1b\[[0-9;]*m//g' "$TMP/err" | head -4)"
fi

cat > "$TMP/nb_str.bx" <<'BX'
letx s: "x"
letx i: 0
letx y: 0
cycle while i <| 2: [
    y = floor(s)
    i = i + 1
]
write(y)
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/nb_str.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 1 ] && err_has "num.floor() requires a number" && err_has "runtime:5:9" && grep -q "loop-jit: entries=1 native=0 errors=0 fallback=1 compiled=0" "$TMP/err"; then
    ok "string argument declines the loop; the VM raises num.floor() requires a number"
else
    bad "loop builtins string decline" "rc=$rc stderr: $(sed 's/\x1b\[[0-9;]*m//g' "$TMP/err" | head -4)"
fi

cat > "$TMP/nb_argerr.bx" <<'BX'
letx z: 0
letx i: 0
letx y: 0
cycle while i <| 2: [
    y = abs(1 / z)
    i = i + 1
]
write(y)
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/nb_argerr.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 1 ] && err_has "division by zero" && err_has "runtime:5:15" && grep -q "loop-jit: entries=1 native=0 errors=1 fallback=0 compiled=1" "$TMP/err"; then
    ok "an error inside a builtin argument fires first in the native loop (division by zero)"
else
    bad "loop builtins arg error" "rc=$rc stderr: $(sed 's/\x1b\[[0-9;]*m//g' "$TMP/err" | head -4)"
fi

cat > "$TMP/nb_edge.bx" <<'BX'
letx i: 0
letx a: 0
letx b: 0
letx c: 0.0
cycle while i <| 2: [
    a = floor(9223372036854775807)
    b = abs(-9223372036854775807 - 1)
    c = sqrt(-0.0) + abs(-0.0)
    i = i + 1
]
write(a, b, str(c))
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/nb_edge.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^-9223372036854775808 -9223372036854775808 -0\.0$" && grep -q "loop-jit: entries=1 native=1 errors=0 fallback=0 compiled=1" "$TMP/err"; then
    ok "huge-int floor/abs and -0.0 abs/sqrt keep the VM's exact results in native code"
else
    bad "loop builtins edge values" "rc=$rc out: $(cat "$TMP/out") stderr: $(cat "$TMP/err")"
fi

# ── JIT loop-body item 9b: pure user-function calls inlined in the native loop
cat > "$TMP/il_int.bx" <<'BX'
func dbl(x: int) -> int: [ <~ x * 2 ]
func clamp4(x: int) -> int: [
    if x <| 0: [ <~ 0 ]
    if x |> 4: [ <~ 4 ]
    <~ x
]
letx i: 0
letx s: 0
cycle while i <| 6: [
    i = i + 1
    s = s + dbl(i) + clamp4(i - 2)
]
write(s)
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/il_int.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^52$" && grep -q "loop-jit: entries=1 native=1 errors=0 fallback=0 compiled=1" "$TMP/err"; then
    ok "a pure int user function (if/return body) is inlined in a native loop"
else
    bad "loop inline int helper" "rc=$rc out: $(cat "$TMP/out") stderr: $(cat "$TMP/err")"
fi

cat > "$TMP/il_float.bx" <<'BX'
func sqf(x: float) -> float: [ <~ x * x ]
func is_pos(x: float) -> bool: [
    if x |> 0.0: [ <~ true ]
    <~ false
]
letx i: 0
letx a: 0.0
letx n: 0
cycle while i <| 5: [
    i = i + 1
    a = a + sqf(1.5)
    if is_pos(float(i) - 2.5): [ n = n + 1 ]
]
write(str(a), n)
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/il_float.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^11.25 3$" && grep -q "loop-jit: entries=1 native=1 errors=0 fallback=0 compiled=1" "$TMP/err"; then
    ok "float and bool-returning user functions are inlined in a native loop"
else
    bad "loop inline float/bool helper" "rc=$rc out: $(cat "$TMP/out") stderr: $(cat "$TMP/err")"
fi

cat > "$TMP/il_math.bx" <<'BX'
resonate "stdlib/math.bx"
letx i: 0
letx s: 0
letx f: 0.0
cycle while i <| 8: [
    i = i + 1
    s = s + max(i, 5) + min(i, 3) + clamp(i, 1, 6)
    f = f + max(float(i), 4.5) + sq(2)
]
write(s, str(f))
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/il_math.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^100 76\.0$" && grep -q "loop-jit: entries=1 native=1 errors=0 fallback=0 compiled=1" "$TMP/err"; then
    ok "stdlib math functions (max/min/clamp/sq from stdlib/math.bx) are inlined in a native loop"
else
    bad "loop inline stdlib math" "rc=$rc out: $(cat "$TMP/out") stderr: $(cat "$TMP/err")"
fi

cat > "$TMP/il_cond.bx" <<'BX'
func is_even(x: int) -> bool: [
    if x % 2 == 0: [ <~ true ]
    <~ false
]
func twice(x: int) -> int: [ <~ x * 2 ]
letx i: 0
letx s: 0
cycle while is_even(i): [ i = i + 1 ]
cycle while not is_even(i): [
    i = i + 1
    s = s + twice(1)
]
cycle 3: [ s = s + twice(2) ]
write(s, i)
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/il_cond.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^14 2$" && grep -q "loop-jit: entries=3 native=3 errors=0 fallback=0 compiled=3" "$TMP/err"; then
    ok "user-function calls in while conditions and cycle N bodies run natively"
else
    bad "loop inline conditions" "rc=$rc out: $(cat "$TMP/out") stderr: $(cat "$TMP/err")"
fi

cat > "$TMP/il_fnvar.bx" <<'BX'
func dbl(x: int) -> int: [ <~ x * 2 ]
letx h: dbl
letx i: 0
letx s: 0
cycle while i <| 4: [
    i = i + 1
    s = s + h(i)
]
write(s)
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/il_fnvar.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^20$" && grep -q "loop-jit: entries=1 native=1 errors=0 fallback=0 compiled=1" "$TMP/err"; then
    ok "a call through a variable holding a function is inlined (same function value)"
else
    bad "loop inline function value" "rc=$rc out: $(cat "$TMP/out") stderr: $(cat "$TMP/err")"
fi

cat > "$TMP/il_err.bx" <<'BX'
func inv(x: int) -> int: [ <~ 12 / x ]
letx i: 0
letx s: 0
cycle while i <| 6: [
    i = i + 1
    s = s + inv(4 - i)
]
write("unreachable", s)
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/il_err.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 1 ] && err_has "division by zero" && err_has "runtime:1:34" && grep -q "loop-jit: entries=1 native=0 errors=1 fallback=0 compiled=1" "$TMP/err"; then
    ok "an error inside an inlined callee reports the callee's line:column (division by zero)"
else
    bad "loop inline callee error" "rc=$rc stderr: $(sed 's/\x1b\[[0-9;]*m//g' "$TMP/err" | head -4)"
fi

cat > "$TMP/il_argerr.bx" <<'BX'
func add(a: int, b: int) -> int: [ <~ a + b ]
letx i: 0
letx z: 0
letx s: 0
cycle while i <| 3: [
    i = i + 1
    s = s + add(i, 10 / z)
]
write(s)
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/il_argerr.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 1 ] && err_has "division by zero" && err_has "runtime:7:23" && grep -q "loop-jit: entries=1 native=0 errors=1 fallback=0 compiled=1" "$TMP/err"; then
    ok "an error in a call argument fires first in native code with the argument's column"
else
    bad "loop inline argument error" "rc=$rc stderr: $(sed 's/\x1b\[[0-9;]*m//g' "$TMP/err" | head -4)"
fi

cat > "$TMP/il_rebind.bx" <<'BX'
func f(x: int) -> int: [ <~ x + 1 ]
func go(n: int) -> int: [
    letx i: 0
    letx s: 0
    cycle while i <| n: [
        i = i + 1
        s = s + f(i)
    ]
    <~ s
]
letx a: go(3)
func f(x: int) -> int: [ <~ x * 10 ]
letx b: go(3)
write(a, b)
BX
# Item 9c (M3): `go`'s loop body now compiles as a native function body, so
# the first call runs native through the function hook; after `f` is rebound
# the second call falls back to the VM, where the loop site is rebuilt with
# the new callee and runs native through the loop hook.
BLOOMX_JIT_LOOP_STATS=1 BLOOMX_JIT_FUNC_STATS=1 "$BIN" "$TMP/il_rebind.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^9 60$" \
   && grep -q "loop-jit: entries=1 native=1 errors=0 fallback=0 compiled=1" "$TMP/err" \
   && grep -q "func-jit: entries=2 native=1 errors=0 fallback=1 compiled=1" "$TMP/err"; then
    ok "a callee rebound between two calls falls back to the VM, whose loop runs native (M3)"
else
    bad "loop inline rebind" "rc=$rc out: $(cat "$TMP/out") stderr: $(grep -E 'loop-jit|func-jit' "$TMP/err")"
fi

cat > "$TMP/il_declines.bx" <<'BX'
letx g: 5
func mut(x: int) -> int: [
    g = g + 1
    <~ x + g
]
letx i: 0
letx a: 0
cycle while i <| 4: [
    i = i + 1
    a = a + mut(i)
]
write(a)
write(g)
BX
BLOOMX_JIT_LOOP_STATS=1 BLOOMX_JIT_FUNC_STATS=1 "$BIN" "$TMP/il_declines.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^40$" && out_has "^9$" && grep -q "loop-jit: entries=1 native=0 errors=0 fallback=1 compiled=0" "$TMP/err" && err_lacks "error\[E"; then
    ok "a callee that assigns to a captured global declines to the VM (same result, no error)"
else
    bad "loop inline global decline" "rc=$rc out: $(cat "$TMP/out") stderr: $(cat "$TMP/err")"
fi

# Item 9c (M4): a callee READING a global is compiled natively with a capture
# snapshot; the loop's call graph fills and type-guards it at every entry.
cat > "$TMP/il_capture.bx" <<'BX'
letx g: 5
func reads_global(x: int) -> int: [ <~ x + g ]
letx i: 0
letx a: 0
cycle while i <| 4: [
    i = i + 1
    a = a + reads_global(i)
]
write(a)
g = 10
cycle while i <| 6: [
    i = i + 1
    a = a + reads_global(i)
]
write(a)
BX
BLOOMX_JIT_LOOP_STATS=1 BLOOMX_JIT_FUNC_STATS=1 "$BIN" "$TMP/il_capture.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^30$" && out_has "^61$" \
   && grep -q "loop-jit: entries=2 native=2 errors=0 fallback=0 compiled=2" "$TMP/err" \
   && grep -q "func-jit: entries=0 native=0 errors=0 fallback=0 compiled=0" "$TMP/err"; then
    ok "M4: a loop's callee reading a global runs native through the call graph, re-reading the snapshot"
else
    bad "loop native callee capture" "rc=$rc out: $(cat "$TMP/out") stderr: $(grep -E 'loop-jit|func-jit' "$TMP/err")"
fi

cat > "$TMP/il_rec.bx" <<'BX'
func fact(n: int) -> int: [
    if n <| 2: [ <~ 1 ]
    <~ n * fact(n - 1)
]
letx i: 0
letx s: 0
cycle while i <| 5: [
    i = i + 1
    s = s + fact(i)
]
write(s)
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/il_rec.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^153$" && grep -q "loop-jit: entries=1 native=1 errors=0 fallback=0 compiled=1" "$TMP/err" && err_lacks "error\[E"; then
    ok "item 9c M2: a recursive callee in a loop body runs native (same result)"
else
    bad "loop inline recursion decline" "rc=$rc out: $(cat "$TMP/out") stderr: $(cat "$TMP/err")"
fi

cat > "$TMP/il_nest.bx" <<'BX'
func inner(x: int) -> int: [ <~ x + 1 ]
func outer(x: int) -> int: [ <~ inner(x) * 2 ]
letx i: 0
letx s: 0
cycle while i <| 4: [
    i = i + 1
    s = s + outer(i)
]
write(s)
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/il_nest.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^28$" && grep -q "loop-jit: entries=1 native=1 errors=0 fallback=0 compiled=1" "$TMP/err" && err_lacks "error\[E"; then
    ok "item 9c M2: a callee calling another user function runs native (same result)"
else
    bad "loop inline nested decline" "rc=$rc out: $(cat "$TMP/out") stderr: $(cat "$TMP/err")"
fi

cat > "$TMP/il_default.bx" <<'BX'
func f(x: int, y: int = 2) -> int: [ <~ x + y ]
letx i: 0
letx s: 0
cycle while i <| 3: [
    i = i + 1
    s = s + f(i)
]
write(s)
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/il_default.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^12$" && grep -q "loop-jit: entries=1 native=0 errors=0 fallback=1 compiled=0" "$TMP/err" && err_lacks "error\[E"; then
    ok "a callee with a defaulted parameter (fewer args than params) declines to the VM"
else
    bad "loop inline default arg decline" "rc=$rc out: $(cat "$TMP/out") stderr: $(cat "$TMP/err")"
fi

cat > "$TMP/il_arity.bx" <<'BX'
func f(a: int, b: int) -> int: [ <~ a + b ]
letx i: 0
cycle while i <| 3: [
    i = i + 1
    write(f(i))
]
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/il_arity.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 1 ] && err_has "wrong number of arguments" && err_has "runtime:5:11" && grep -q "loop-jit: entries=1 native=0 errors=0 fallback=1 compiled=0" "$TMP/err"; then
    ok "a wrong-arity call declines to the VM, which raises its exact error"
else
    bad "loop inline wrong arity" "rc=$rc stderr: $(sed 's/\x1b\[[0-9;]*m//g' "$TMP/err" | head -4)"
fi

cat > "$TMP/il_errcaught.bx" <<'BX'
func inv(x: int) -> int: [ <~ 12 / x ]
letx i: 0
letx s: 0
letx msg: ""
try: [
    cycle while i <| 6: [
        i = i + 1
        s = s + inv(4 - i)
    ]
] catch e: [
    msg = e
]
write(s, i, msg)
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/il_errcaught.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^22 4 division by zero$" && grep -q "loop-jit: entries=1 native=0 errors=1 fallback=0 compiled=1" "$TMP/err"; then
    ok "an error inside an inlined callee inside try/catch is caught with the VM's message"
else
    bad "loop inline caught error" "rc=$rc out: $(cat "$TMP/out") stderr: $(cat "$TMP/err")"
fi

# ── function-body JIT (item 9c, M1) ─────────────────────────────────────────
cat > "$TMP/fn_basic.bx" <<'BX'
func add(a: int, b: int) -> int: [ <~ a + b ]
func blend(a: int, x: float, flag: bool) -> float: [
    letx r: x * 2.0
    if flag: [ r = r + float(a) ]
    <~ r
]
func is_even(n: int) -> bool: [ <~ n % 2 == 0 ]
letx v1: add(2, 3)
letx v2: blend(4, 1.5, true)
letx v3: is_even(8)
letx v4: is_even(9)
letx v5: add(10, 20)
write(v1, str(v2), v3, v4, v5)
BX

cat > "$TMP/fn_catch.bx" <<'BX'
func divv(a: int, b: int) -> int: [
    letx q: a / b
    <~ q
]
letx msg: ""
try: [
    letx r: divv(10, 0)
    write("unreachable", r)
] catch e: [
    msg = e
]
write("caught: " + msg)
BX

cat > "$TMP/fn_err.bx" <<'BX'
func divv(a: int, b: int) -> int: [
    letx q: a / b
    <~ q
]
write("before")
write(divv(10, 0))
BX

cat > "$TMP/fn_decl.bx" <<'BX'
letx g: 3
func rg(x: int) -> int: [ <~ x + g ]
func fact(n: int) -> int: [
    if n <= 1: [ <~ 1 ]
    <~ n * fact(n - 1)
]
func dflt(a: int, b: int = 5) -> int: [ <~ a + b ]
func lp(n: int) -> int: [
    letx i: 0
    cycle while i <| n: [ i = i + 1 ]
    <~ i
]
func sg(x: int) -> str: [ <~ "v" + str(x) ]
letx a: rg(1)
letx b: fact(6)
letx c: dflt(1)
letx d: lp(4)
letx e: sg(7)
write(a, b, c, d, e)
BX

# func-jit stats invariant: native == entries - errors - fallback
fn_invariant() {
    awk '/^func-jit:/ {
        for (i = 2; i <= NF; i++) { split($i, kv, "="); v[kv[1]] = kv[2] + 0 }
        exit !(v["entries"] >= 0 && v["native"] >= 0 && v["errors"] >= 0 \
               && v["fallback"] >= 0 && \
               v["native"] == v["entries"] - v["errors"] - v["fallback"])
    }' "$1"
}

BLOOMX_JIT_FUNC_STATS=1 "$BIN" "$TMP/fn_basic.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^5 7\.0 true false 30$" \
   && grep -q "func-jit: entries=5 native=5 errors=0 fallback=0 compiled=3" "$TMP/err" \
   && fn_invariant "$TMP/err"; then
    ok "leaf function bodies run native (int/float/bool args, three specializations)"
else
    bad "func-jit native calls" "rc=$rc out: $(cat "$TMP/out") stderr: $(grep func-jit "$TMP/err")"
fi

BLOOMX_JIT_FUNC_STATS=1 "$BIN" "$TMP/fn_catch.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^caught: division by zero$" \
   && grep -q "func-jit: entries=1 native=0 errors=1 fallback=0 compiled=1" "$TMP/err" \
   && fn_invariant "$TMP/err"; then
    ok "a runtime error inside a native function body is caught with the VM's message"
else
    bad "func-jit caught error" "rc=$rc out: $(cat "$TMP/out") stderr: $(grep func-jit "$TMP/err")"
fi

BLOOMX_JIT_FUNC_STATS=1 "$BIN" "$TMP/fn_err.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 1 ] && out_has "^before$" && err_has "division by zero" \
   && err_has "runtime:2:15" \
   && grep -q "func-jit: entries=1 native=0 errors=1 fallback=0 compiled=1" "$TMP/err" \
   && fn_invariant "$TMP/err"; then
    ok "uncaught native error reports the failing node's line:column and exit code 1"
else
    bad "func-jit uncaught error" "rc=$rc $(sed 's/\x1b\[[0-9;]*m//g' "$TMP/err" | grep -E 'error\[|-->' | head -2) $(grep func-jit "$TMP/err")"
fi

BLOOMX_JIT_FUNC_STATS=1 "$BIN" "$TMP/fn_decl.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^4 720 6 4 v7$" \
   && grep -q "func-jit: entries=4 native=3 errors=0 fallback=1 compiled=3" "$TMP/err" \
   && fn_invariant "$TMP/err"; then
    ok "unsupported bodies (default arg, string return) decline; global read, recursion and loops run native (M3/M4)"
else
    bad "func-jit declines" "rc=$rc out: $(cat "$TMP/out") stderr: $(grep func-jit "$TMP/err")"
fi

BLOOMX_JIT_FUNC_STATS=1 "$BIN" --profile "$TMP/fn_basic.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^5 7\.0 true false 30$" \
   && grep -q "func-jit: entries=0 native=0 errors=0 fallback=0" "$TMP/err" \
   && err_has "=== profile ===" && err_lacks "jit declines"; then
    ok "--profile skips native function execution and profiles the VM as before"
else
    bad "func-jit --profile" "rc=$rc stderr: $(grep -E 'func-jit|jit declines' "$TMP/err" | head -3)"
fi

BLOOMX_JIT_FUNC_STATS=1 "$BIN" --profile "$TMP/fn_decl.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^4 720 6 4 v7$" && err_has "jit declines" \
   && grep -Eq "^  func +13:[0-9]+ +1 +spec-declined x1" "$TMP/err"; then
    ok "--profile names a declined function body at its definition"
else
    bad "func-jit --profile decline" "rc=$rc $(grep -A6 'jit declines' "$TMP/err")"
fi

# ── Item 9c (M2): native calls in function bodies ───────────────────────────
# The example covers multiple call sites, nested calls in arguments, direct
# and mutual recursion, float/bool results, a reassigned callee (fallback for
# that entry), a caught callee error and loop bodies calling native code.
BLOOMX_JIT_FUNC_STATS=1 BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$ROOT/examples/05-torture/test_jit_func_calls.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^5 10 35 7$" && out_has "^6765 500500 true true false$" \
   && out_has "^8\.5 false true$" && out_has "^31$" && out_has "^104$" \
   && out_has "^e:division by zero$" && out_has "^154$" && out_has "^65$" \
   && grep -q "func-jit: entries=16 native=14 errors=1 fallback=1 compiled=13" "$TMP/err" \
   && grep -q "loop-jit: entries=2 native=2 errors=0 fallback=0 compiled=2" "$TMP/err" \
   && fn_invariant "$TMP/err"; then
    ok "M2: function bodies with calls run native (recursion, mutual recursion, nested args, loop calls)"
else
    bad "M2 native calls" "rc=$rc out: $(cat "$TMP/out") stderr: $(grep -E 'func-jit|loop-jit' "$TMP/err")"
fi

# Error raised inside a native callee: the report points at the callee's own
# failing node, not the caller's call site.
BLOOMX_JIT_FUNC_STATS=1 "$BIN" "$ROOT/examples/05-torture/error_jit_func_call_line.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 1 ] && out_has "^before$" && err_has "division by zero" && err_has "runtime:6:44" \
   && grep -q "func-jit: entries=1 native=0 errors=1 fallback=0 compiled=1" "$TMP/err" \
   && fn_invariant "$TMP/err"; then
    ok "M2: uncaught error in a native callee reports the callee's line:column"
else
    bad "M2 callee error position" "rc=$rc $(sed 's/\x1b\[[0-9;]*m//g' "$TMP/err" | grep -E 'error\[|-->' | head -2) $(grep func-jit "$TMP/err")"
fi

# Unbounded native recursion: the depth guard reports the VM's exact error at
# the recursive call site.
BLOOMX_JIT_FUNC_STATS=1 "$BIN" "$ROOT/examples/05-torture/error_jit_func_call_overflow.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 1 ] && out_has "^before$" && err_has "call stack overflow" && err_has "runtime:7:8" \
   && grep -q "func-jit: entries=1 native=0 errors=1 fallback=0 compiled=1" "$TMP/err" \
   && fn_invariant "$TMP/err"; then
    ok "M2: native recursion overflow reports 'call stack overflow' at the call site"
else
    bad "M2 call stack overflow" "rc=$rc $(sed 's/\x1b\[[0-9;]*m//g' "$TMP/err" | grep -E 'error\[|-->' | head -2) $(grep func-jit "$TMP/err")"
fi

# Loop body calling a recursive function (native_call state) that errors:
# uncaught, the callee's failing node is reported.
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$ROOT/examples/05-torture/error_jit_loop_native_call_err.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 1 ] && ! out_has "unreachable" && err_has "division by zero" && err_has "runtime:9:25" \
   && grep -q "loop-jit: entries=1 native=0 errors=1 fallback=0 compiled=1" "$TMP/err"; then
    ok "M2: uncaught error in a loop's native callee reports the callee's line:column"
else
    bad "M2 loop native-call error" "rc=$rc $(sed 's/\x1b\[[0-9;]*m//g' "$TMP/err" | grep -E 'error\[|-->' | head -2) $(grep loop-jit "$TMP/err")"
fi

# Caught error in a loop's native callee: the loop variables are written back
# (the assignment before the failing call is visible in catch).
cat > "$TMP/m2_loop_catch.bx" <<'BX'
func recbad(n: int) -> int: [
    if n <| 0: [ <~ 0 ]
    letx z: n - n
    <~ recbad(n - 1) + (10 / z)
]
letx i: 0
letx total: 5
try: [
    cycle while i <| 4: [
        total = total + recbad(i)
        i = i + 1
    ]
    write("done", total)
] catch e: [
    write("caught", e, "i", i, "total", total)
]
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/m2_loop_catch.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^caught division by zero i 0 total 5$" \
   && grep -q "loop-jit: entries=1 native=0 errors=1 fallback=0 compiled=1" "$TMP/err"; then
    ok "M2: caught error from a loop's native callee writes the loop variables back"
else
    bad "M2 loop native-call caught" "rc=$rc out: $(cat "$TMP/out") stderr: $(grep loop-jit "$TMP/err")"
fi

# A callee reassigned between two entries: the first entry runs native, the
# second falls back to the VM for the new function value (same result).
cat > "$TMP/m2_redef.bx" <<'BX'
func k(x: int) -> int: [ <~ x + 1 ]
func use(x: int) -> int: [ <~ k(x) * 2 ]
write(use(5))
k = func(x: int) -> int: [ <~ x + 100 ]
write(use(5))
BX
BLOOMX_JIT_FUNC_STATS=1 "$BIN" "$TMP/m2_redef.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^12$" && out_has "^210$" \
   && grep -q "func-jit: entries=3 native=2 errors=0 fallback=1 compiled=2" "$TMP/err" \
   && fn_invariant "$TMP/err"; then
    ok "M2: a reassigned callee makes the next entry fall back to the VM"
else
    bad "M2 callee reassigned" "rc=$rc out: $(cat "$TMP/out") stderr: $(grep func-jit "$TMP/err")"
fi

# --profile: the probe compiles the call graph but runs no native code.
BLOOMX_JIT_FUNC_STATS=1 "$BIN" --profile "$ROOT/examples/05-torture/test_jit_func_calls.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^6765 500500 true true false$" \
   && grep -q "func-jit: entries=0 native=0 errors=0 fallback=0" "$TMP/err" \
   && err_lacks "func .*shape x"; then
    ok "M2: --profile skips native calls and reports no shape decline for call bodies"
else
    bad "M2 --profile" "rc=$rc stderr: $(grep -E 'func-jit|func ' "$TMP/err" | head -4)"
fi

# ── Item 9c (M3): loops inside native function bodies ───────────────────────
# The example covers while / cycle N / float loops inside function bodies,
# nested loops with break/continue at each level, switch in a loop, early
# returns inside a loop, recursion + loops, float/bool accumulators, caught
# loop errors, and two bodies that decline to the VM (a list parameter and
# `cycle each`).
BLOOMX_JIT_FUNC_STATS=1 "$BIN" "$ROOT/examples/05-torture/test_jit_func_loops.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^4950 46 35 3 6$" && out_has "^60 227 13 56$" \
   && out_has "^3\.0 4\.0 false false$" && out_has "^e:division by zero$" && out_has "^10$" \
   && grep -q "func-jit: entries=16 native=14 errors=2 fallback=0 compiled=15" "$TMP/err" \
   && fn_invariant "$TMP/err"; then
    ok "M3/M4: loops inside function bodies run native (while, cycle N, nested, break/continue, switch, early return, list parameter, cycle each)"
else
    bad "M3 function loops" "rc=$rc out: $(cat "$TMP/out") stderr: $(grep func-jit "$TMP/err")"
fi

# exit(code) inside a loop in a native function body: the cold exit stub
# returns status 3 and the runner exits with the code right away.
BLOOMX_JIT_FUNC_STATS=1 "$BIN" "$ROOT/examples/05-torture/error_jit_func_exit.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 7 ] && out_has "^start$" && out_lacks "unreachable" \
   && grep -q "func-jit: entries=1 native=1 errors=0 fallback=0 compiled=1" "$TMP/err" \
   && fn_invariant "$TMP/err"; then
    ok "M3: exit(7) inside a native function-body loop exits with code 7 at once"
else
    bad "M3 function exit" "rc=$rc out: $(cat "$TMP/out") stderr: $(grep func-jit "$TMP/err")"
fi

# Uncaught error in a loop inside a native function body: message and
# line:column are the failing node's, with exit code 1.
BLOOMX_JIT_FUNC_STATS=1 "$BIN" "$ROOT/examples/05-torture/error_jit_func_loop_line.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 1 ] && out_has "^before$" && out_lacks "unreachable" \
   && err_has "division by zero" && err_has "runtime:9:21" \
   && grep -q "func-jit: entries=1 native=0 errors=1 fallback=0 compiled=1" "$TMP/err" \
   && fn_invariant "$TMP/err"; then
    ok "M3: uncaught error in a native function-body loop reports the failing node's line:column"
else
    bad "M3 function loop error" "rc=$rc $(sed 's/\x1b\[[0-9;]*m//g' "$TMP/err" | grep -E 'error\[|-->' | head -2) $(grep func-jit "$TMP/err")"
fi

# --profile: the probe compiles the loop bodies (and, since M4, the
# list-parameter / `cycle each` bodies too) but runs no native code; no
# function body is a shape decline any more.
BLOOMX_JIT_FUNC_STATS=1 "$BIN" --profile "$ROOT/examples/05-torture/test_jit_func_loops.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^4950 46 35 3 6$" \
   && grep -q "func-jit: entries=0 native=0 errors=0 fallback=0" "$TMP/err" \
   && err_has "jit declines" && err_lacks "func .*shape x"; then
    ok "M3/M4: --profile skips native loop bodies and reports no shape-declined function body"
else
    bad "M3 --profile" "rc=$rc stderr: $(grep -E 'func-jit|func ' "$TMP/err" | head -4)"
fi

# A recursive function whose body runs a native loop: native depth guard.
cat > "$TMP/m3_recloop.bx" <<'BX'
func r(n: int) -> int: [
    if n <= 0: [ <~ 0 ]
    letx s: 0
    cycle 3: [ s = s + 1 ]
    <~ r(n - 1) + s
]
write(r(300))
BX
BLOOMX_JIT_FUNC_STATS=1 "$BIN" "$TMP/m3_recloop.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^900$" \
   && grep -q "func-jit: entries=1 native=1 errors=0 fallback=0 compiled=1" "$TMP/err" \
   && fn_invariant "$TMP/err"; then
    ok "M3: a recursive function with a loop in its body runs native (recursion stays in native frames)"
else
    bad "M3 recursive loop" "rc=$rc out: $(cat "$TMP/out") stderr: $(grep func-jit "$TMP/err")"
fi

# ── Item 9c (M4): captured scalars and list parameters ──────────────────────
# The example covers list parameters (indexing, `cycle each` one and two
# variables, float lists), captured globals re-read per call, one capture
# snapshot shared by a caller and its callees, capture + list recursion,
# shadowing, caught index errors, and the decline paths (mixed / empty list,
# assignment to a captured global) which fall back to the VM with the same
# output.
BLOOMX_JIT_FUNC_STATS=1 "$BIN" "$ROOT/examples/05-torture/test_jit_func_list.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^1 4 5\.0$" && out_has "^10 20 7\.0$" && out_has "^17 105 10$" \
   && out_has "^21 104 40$" && out_has "^57 57 64$" \
   && out_has "^e:list index out of range$" && out_has "^e:list index must be an integer$" \
   && out_has "^2\.5$" && out_has "^0$" && out_has "^3 3$" \
   && grep -q "func-jit: entries=19 native=14 errors=1 fallback=4 compiled=10" "$TMP/err" \
   && fn_invariant "$TMP/err"; then
    ok "M4: list parameters and captured scalars run native (index, cycle each, float list, shared snapshot, recursion)"
else
    bad "M4 function lists" "rc=$rc out: $(cat "$TMP/out" | tr '\n' '|') stderr: $(grep func-jit "$TMP/err")"
fi

# --profile: the probe compiles the M4 bodies but runs no native code; the
# mixed / empty list arguments are value-type declines and no function body
# is a shape decline.
BLOOMX_JIT_FUNC_STATS=1 "$BIN" --profile "$ROOT/examples/05-torture/test_jit_func_list.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^57 57 64$" \
   && grep -q "func-jit: entries=0 native=0 errors=0 fallback=0" "$TMP/err" \
   && grep -Eq "^  func +24:[0-9]+ +2 +value-type x1, spec-declined x1" "$TMP/err" \
   && grep -Eq "^  loop +58:[0-9]+ +2 +spec-declined x2" "$TMP/err" \
   && err_lacks "func .*shape x"; then
    ok "M4: --profile skips native list/capture bodies and reports value-type declines for mixed/empty list arguments"
else
    bad "M4 --profile" "rc=$rc stderr: $(grep -E 'func-jit|func |loop ' "$TMP/err" | head -6)"
fi

# Uncaught list index error in a native function body reading a list
# parameter: message and line:column are the `[` node's, exit code 1.
for ex in "oob|list index out of range|entries=1 native=0 errors=1 fallback=0 compiled=1" \
          "idx|list index must be an integer|entries=1 native=0 errors=0 fallback=1 compiled=0"; do
    name=$(printf '%s' "$ex" | cut -d'|' -f1)
    m=$(printf '%s' "$ex" | cut -d'|' -f2)
    want=$(printf '%s' "$ex" | cut -d'|' -f3)
    f="$ROOT/examples/05-torture/error_jit_func_list_$name.bx"
    BLOOMX_JIT_FUNC_STATS=1 "$BIN" "$f" >"$TMP/out" 2>"$TMP/err"
    rc=$?
    if [ $rc -eq 1 ] && out_has "^before$" && out_lacks "unreachable" \
       && err_has "$m" && err_has "runtime:6:44" \
       && grep -q "func-jit: $want" "$TMP/err" \
       && fn_invariant "$TMP/err"; then
        ok "M4: uncaught '$m' reports the failing node's line:column and exit code 1"
    else
        bad "M4 list error ($name)" "rc=$rc $(sed 's/\x1b\[[0-9;]*m//g' "$TMP/err" | grep -E 'error\[|-->' | head -2) $(grep func-jit "$TMP/err")"
    fi
done

# A captured scalar shared through a call graph: the snapshot is rebuilt on
# every entry (k = 10 is seen by the next native call), and a capture whose
# type no longer matches the compiled specialization falls back to the VM,
# which raises its exact error (catchable).
cat > "$TMP/m4_capture.bx" <<'BX'
letx k: 3
func addk(n: int) -> int: [ <~ n + k ]
func twice(n: int) -> int: [ <~ addk(n) + addk(n) ]
write(twice(4))
k = 10
write(twice(4))
k = "x"
letx m: ""
try: [ m = "v:" + str(addk(1)) ] catch e: [ m = "e:" + e ]
write(m)
BX
BLOOMX_JIT_FUNC_STATS=1 "$BIN" "$TMP/m4_capture.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^14$" && out_has "^28$" \
   && out_has "^e:type mismatch in binary operation$" \
   && grep -q "func-jit: entries=3 native=2 errors=0 fallback=1 compiled=1" "$TMP/err" \
   && fn_invariant "$TMP/err"; then
    ok "M4: a shared capture snapshot is rebuilt per call and a retyped capture falls back to the VM"
else
    bad "M4 capture retype" "rc=$rc out: $(cat "$TMP/out" | tr '\n' '|') stderr: $(grep func-jit "$TMP/err")"
fi

# ── JIT A1: try/catch statements inside loop and function bodies ────────────
# A try/catch inside the loop body compiles natively: the landing pads route
# arithmetic errors, negative sqrt and native-callee errors to the catch
# block and keep uncaught errors / exit() on their historical paths.
cat > "$TMP/a1_loop.bx" <<'BX'
func boom(x: int) -> int: [ <~ 100 / x ]
letx i: 0
letx s: 0
cycle while i <| 5: [
    try: [ s = s + 10 / (i - 1) + boom(i - 2) ] catch e: [ s = s + 1000 ]
    i = i + 1
]
write(s)
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/a1_loop.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^2098$" \
   && grep -q "loop-jit: entries=1 native=1 errors=0 fallback=0 compiled=1" "$TMP/err"; then
    ok "A1: try/catch inside a loop body runs native and catches errors"
else
    bad "A1 try in loop" "rc=$rc out: $(cat "$TMP/out" | tr '\n' '|') stderr: $(grep loop-jit "$TMP/err")"
fi

cat > "$TMP/a1_func.bx" <<'BX'
func g(n: int) -> int: [
    letx t: 0
    cycle while n >= 1: [
        try: [ t = t + 100 / (n - 1) ] catch e: [ t = t + 1000 ]
        n = n - 1
    ]
    <~ t
]
write(g(3))
BX
BLOOMX_JIT_FUNC_STATS=1 "$BIN" "$TMP/a1_func.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^1150$" && grep -q "func-jit: entries=1 native=1 errors=0 fallback=0 compiled=1" "$TMP/err"; then
    ok "A1: try/catch inside a function-body loop runs native"
else
    bad "A1 try in function loop" "rc=$rc out: $(cat "$TMP/out" | tr '\n' '|') stderr: $(grep func-jit "$TMP/err")"
fi

# Uncaught error in the catch block keeps the VM's message, position and exit
# code; exit() inside a try block is never caught (status 9, no catch run).
cat > "$TMP/a1_catch_err.bx" <<'BX'
letx i: 0
letx s: 0
cycle while i <| 5: [
    try: [ s = s + 10 / (i - 1) ] catch e: [ s = s + (1 / 0) ]
    i = i + 1
]
write(s)
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/a1_catch_err.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 1 ] && err_has "runtime:4:57" && err_has "division by zero" \
   && grep -q "loop-jit: entries=1 native=0 errors=1 fallback=0 compiled=1" "$TMP/err"; then
    ok "A1: uncaught error in a native catch block reports the VM position and exit code"
else
    bad "A1 catch error" "rc=$rc $(sed 's/\x1b\[[0-9;]*m//g' "$TMP/err" | grep -E 'error\[|-->' | head -2) $(grep loop-jit "$TMP/err")"
fi

cat > "$TMP/a1_exit.bx" <<'BX'
letx i: 0
letx s: 0
cycle while i <| 5: [
    try: [
        s = s + 1
        if i == 2: [ exit(9) ]
    ] catch e: [ s = s + 100 ]
    i = i + 1
]
write(s)
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/a1_exit.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 9 ] && [ ! -s "$TMP/out" ] \
   && grep -q "loop-jit: entries=1 native=1 errors=0 fallback=0 compiled=1" "$TMP/err"; then
    ok "A1: exit() inside a native try block is not catchable (exit status 9)"
else
    bad "A1 exit in try" "rc=$rc out: $(cat "$TMP/out" | tr '\n' '|') stderr: $(grep loop-jit "$TMP/err")"
fi

# Shapes the native path cannot mirror faithfully decline to the VM: a name
# declared inside a try block and read after it, and a break targeting a loop
# that encloses the try (the VM's jump leaks a try frame there).
cat > "$TMP/a1_leak.bx" <<'BX'
letx i: 0
letx s: 0
cycle while i <| 3: [
    try: [ letx hidden: 5 ] catch e: [ ]
    s = s + hidden
    i = i + 1
]
write(s)
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/a1_leak.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^15$" \
   && grep -q "loop-jit: entries=0 native=0 errors=0 fallback=0 compiled=0" "$TMP/err" \
   && err_lacks "jit declines"; then
    ok "A1: a try-block local read outside the try declines to the VM"
else
    bad "A1 try-block local leak" "rc=$rc out: $(cat "$TMP/out" | tr '\n' '|') stderr: $(grep loop-jit "$TMP/err")"
fi

# The same leak through nested try blocks: a `letx` in an inner try block
# shadows an outer variable for the rest of the enclosing real scope (the VM
# compiles try/catch without a scope push), so the later assignment must
# decline to the VM as well (fuzzer find, seed 2).
cat > "$TMP/a1_leak2.bx" <<'BX'
letx tv: 0
letx ti: 0
cycle while ti <| 3: [
    ti = ti + 1
    try: [
        try: [ letx tv: 7 ] catch e2: [ tv = tv + 1000 ]
    ] catch e: [ tv = tv + 1000 ]
    tv = tv + 1
]
write(tv)
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/a1_leak2.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^0$" \
   && grep -q "loop-jit: entries=0 native=0 errors=0 fallback=0 compiled=0" "$TMP/err"; then
    ok "A1: a nested try-block local shadowing an outer name declines to the VM"
else
    bad "A1 nested try-block local leak" "rc=$rc out: $(cat "$TMP/out" | tr '\n' '|') stderr: $(grep loop-jit "$TMP/err")"
fi

cat > "$TMP/a1_brk.bx" <<'BX'
letx i: 0
letx s: 0
cycle while i <| 40: [
    try: [
        i = i + 1
        if i % 2 == 0: [ continue ]
        s = s + 1
    ] catch e: [ s = s + 100 ]
]
write(s, i)
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/a1_brk.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^420 40$" \
   && grep -q "loop-jit: entries=0 native=0 errors=0 fallback=0 compiled=0" "$TMP/err"; then
    ok "A1: a continue targeting a loop enclosing the try declines to the VM (frame leak parity)"
else
    bad "A1 break out of try" "rc=$rc out: $(cat "$TMP/out" | tr '\n' '|') stderr: $(grep loop-jit "$TMP/err")"
fi

# The torture example runs every non-declined loop natively (8 native
# entries, 8 compiled sites) and exits 0; the two function-body f() calls
# with `<~` inside a try block decline to the VM (2 native, 2 fallback).
if BLOOMX_JIT_LOOP_STATS=1 BLOOMX_JIT_FUNC_STATS=1 "$BIN" "$ROOT/examples/05-torture/test_jit_try_loops.bx" >"$TMP/out" 2>"$TMP/err" \
   && out_has "^div0 15$" && out_has "^mod0 12$" && out_has "^sqrt 6\.0$" \
   && out_has "^callee 1083$" \
   && out_has "^twotry 3000$" && out_has "^nested 1$" && out_has "^overflow 14$" \
   && out_has "^continue 39 40$" && out_has "^innercont 40$" \
   && out_has "^func -1 25 1150$" \
   && out_has "^slow 4000$" && out_has "^leak 15$" \
   && grep -q "loop-jit: entries=8 native=8 errors=0 fallback=0 compiled=8" "$TMP/err" \
   && grep -q "func-jit: entries=4 native=2 errors=0 fallback=2 compiled=2" "$TMP/err"; then
    ok "A1: try/catch torture example runs native with the expected fallbacks"
else
    bad "A1 torture example" "rc=$rc out: $(cat "$TMP/out" | tr '\n' '|') stderr: $(grep -E 'loop-jit|func-jit' "$TMP/err" | tr '\n' ' ')"
fi

# ── A2 (B3): top-level if/elif/else block JIT ───────────────────────────────
cat > "$TMP/a2_basic.bx" <<'BX'
letx a: 7
letx b: 3.5
letx flag: true
letx q: 1
if q == 1: [
    if a == 7: [ q = q + 41 ] else: [ q = 0 ]
] else: [ q = q - 1 ]
if a |> 3: [
    letx t: a * 2
    b = b + 1.5
    flag = false
    q = q + t
] elif a == 0: [ q = 0 ] else: [ q = -1 ]
if flag: [ q = q + 100 ] else: [ q = q + 1 ]
if not flag: [ q = q + 7 ]
write("state", q, b, flag)
BX
BLOOMX_JIT_BLOCK_STATS=1 BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/a2_basic.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^state 64 5\.0 false$" \
   && grep -q "block-jit: entries=4 native=4 errors=0 fallback=0 compiled=4" "$TMP/err" \
   && grep -q "loop-jit: entries=0 native=0 errors=0 fallback=0 compiled=0" "$TMP/err"; then
    ok "A2: top-level if/elif/else runs native (int/float/bool, letx, nested if)"
else
    bad "A2 basic block" "rc=$rc out: $(cat "$TMP/out" | tr '\n' '|') stderr: $(grep -E 'block-jit|loop-jit' "$TMP/err" | tr '\n' ' ')"
fi

cat > "$TMP/a2_err.bx" <<'BX'
letx z: 0
letx w: 5
letx q: 0
if w |> 1: [ q = q + 10 / z ]
write(q)
BX
BLOOMX_JIT_BLOCK_STATS=1 "$BIN" "$TMP/a2_err.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -ne 0 ] && [ ! -s "$TMP/out" ] \
   && err_has "runtime:4:25" && err_has "division by zero" \
   && grep -q "block-jit: entries=1 native=0 errors=1 fallback=0 compiled=1" "$TMP/err"; then
    ok "A2: uncaught error in a native block reports the VM position and exit code"
else
    bad "A2 error position" "rc=$rc out: $(cat "$TMP/out" | tr '\n' '|') stderr: $(sed 's/\x1b\[[0-9;]*m//g' "$TMP/err" | grep -E -- '-->|block-jit' | tr '\n' ' ')"
fi

cat > "$TMP/a2_decline.bx" <<'BX'
letx s: "x"
letx q: 0
if s == "x": [ q = 1 ] else: [ q = 2 ]
func dbl(x: int) -> int: [ <~ x * 2 ]
if q == 2: [ q = dbl(q) ] else: [ q = 0 ]
write("q", q)
BX
BLOOMX_JIT_BLOCK_STATS=1 "$BIN" "$TMP/a2_decline.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^q 0$" \
   && grep -q "block-jit: entries=0 native=0 errors=0 fallback=0 compiled=0" "$TMP/err"; then
    ok "A2: string comparison and user calls decline the block to the VM"
else
    bad "A2 shape decline" "rc=$rc out: $(cat "$TMP/out" | tr '\n' '|') stderr: $(grep block-jit "$TMP/err")"
fi
if "$BIN" --profile "$TMP/a2_decline.bx" >"$TMP/out" 2>"$TMP/err" \
   && (grep -qE "block[[:space:]]+[0-9]+:[0-9]+.*shape" "$TMP/out" "$TMP/err"); then
    ok "A2: --profile reports declined block sites by name"
else
    bad "A2 profile block name" "$(grep -hE 'block|shape' "$TMP/out" "$TMP/err" | head -4 | tr '\n' '|')"
fi

cat > "$TMP/a2_typechange.bx" <<'BX'
letx q: 4
if q == 4: [ q = q + 2.5 ] else: [ q = 0 ]
write("tc", q, str(q))
BX
BLOOMX_JIT_BLOCK_STATS=1 "$BIN" "$TMP/a2_typechange.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^tc 6.5 6.5$" \
   && grep -q "block-jit: entries=1 native=0 errors=0 fallback=1 compiled=0" "$TMP/err"; then
    ok "A2: a branch that changes a variable's type falls back to the VM"
else
    bad "A2 type-change fallback" "rc=$rc out: $(cat "$TMP/out" | tr '\n' '|') stderr: $(grep block-jit "$TMP/err")"
fi

# The torture example runs 10 of its 11 block sites natively (Polish 2: the
# `and` condition now compiles; the string comparison and the user call
# decline; the type-change block falls back at run time); the loop keeps its if inside the loop site
# and the function keeps its if inside the function site.
if BLOOMX_JIT_BLOCK_STATS=1 BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$ROOT/examples/05-torture/test_jit_if_block.bx" >"$TMP/out" 2>"$TMP/err" \
   && out_has "^simple 15 5\.0$" && out_has "^elif 39$" && out_has "^bool 11 false$" \
   && out_has "^scope 100 59$" && out_has "^nested 2$" && out_has "^float 1.5$" \
   && out_has "^mod -6$" && out_has "^str 11$" && out_has "^call 14$" \
   && out_has "^loop 80$" && out_has "^func 8 4$" && out_has "^typechange 6.5$" \
   && grep -q "block-jit: entries=11 native=10 errors=0 fallback=1 compiled=10" "$TMP/err" \
   && grep -q "loop-jit: entries=1 native=1 errors=0 fallback=0 compiled=1" "$TMP/err"; then
    ok "A2: if/elif/else torture example runs native with the expected fallbacks"
else
    bad "A2 torture example" "rc=$? out: $(cat "$TMP/out" | tr '\n' '|') stderr: $(grep -E 'block-jit|loop-jit' "$TMP/err" | tr '\n' ' ')"
fi

# A `letx` executed inside a try block binds in the enclosing real scope at
# run time (try does not push a scope).  A binary-expression JIT runner that
# cached or hinted an outer slot for the same name on an earlier iteration
# must notice the nearer shadowing binding and fall back to the VM's lookup
# (fuzzer find, seed 7: the catch body divides by the inner v2 = 0).
cat > "$TMP/a2_shadow.bx" <<'BX'
letx v0: -3037000500
letx v1: 1.0e308
letx v2: -1
letx tv: 0
letx ti: 0
ti = 1
cycle while ti <| 6: [
    ti = ti + 1
    try: [
        tv = (100 / (ti - 2))
        try: [
            letx v2: (4611686018427387904 / -9223372036854775807)
            v0 = ((9223372036854775807 * (true * 3037000499)) % (true % (ti % v2)))
        ] catch e2: [
            tv = ((ti + tv) / ((v1 >= 2.0) * v0))
        ]
    ] catch e: [
        v0 = (v0 / v2)
    ]
]
BX
"$BIN" "$TMP/a2_shadow.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -ne 0 ] && [ ! -s "$TMP/out" ] && err_has "runtime:18:18" \
   && err_has "division by zero"; then
    ok "JIT: a letx inside a try shadows a cached outer slot for expression JITs"
else
    bad "JIT shadowed letx slot hint" "rc=$rc out: $(cat "$TMP/out" | tr '\n' '|') stderr: $(sed 's/\x1b\[[0-9;]*m//g' "$TMP/err" | head -4 | tr '\n' ' ')"
fi

# ── A3 (B7): exit inside a JIT'd top-level if block ─────────────────────────
# `exit(code)`, `exit()` and `</>` in a native block return status 3 from the
# block runner, which calls exit(code) right away: same exit status as the
# VM's OP_EXIT, no writeback, not catchable.  A code expression that raises
# its own error reports the VM's message/line/column first; a non-int code
# declines the block so the VM raises "exit code must be an integer".
cat > "$TMP/a3_exit.bx" <<'BX'
letx x: 5
letx s: 0
if x |> 0: [
    s = s + 10
    exit(x + 2)
]
write("after", s)
BX
BLOOMX_JIT_BLOCK_STATS=1 "$BIN" "$TMP/a3_exit.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 7 ] && [ ! -s "$TMP/out" ] \
   && grep -q "block-jit: entries=1 native=1 errors=0 fallback=0 compiled=1" "$TMP/err"; then
    ok "A3: exit(code) inside a native top-level block sets the exit status"
else
    bad "A3 exit(code) in block" "rc=$rc out: $(cat "$TMP/out" | tr '\n' '|') stderr: $(grep block-jit "$TMP/err")"
fi

cat > "$TMP/a3_bracket.bx" <<'BX'
letx x: 5
letx s: 0
if x <| 0: [
    s = s + 1
] elif x == 5: [
    s = s + 2
    </>
] else: [
    exit(4)
]
write("after", s)
BX
BLOOMX_JIT_BLOCK_STATS=1 "$BIN" "$TMP/a3_bracket.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && [ ! -s "$TMP/out" ] \
   && grep -q "block-jit: entries=1 native=1 errors=0 fallback=0 compiled=1" "$TMP/err"; then
    ok "A3: </> inside an elif branch exits with status 0 natively"
else
    bad "A3 </> in elif" "rc=$rc out: $(cat "$TMP/out" | tr '\n' '|') stderr: $(grep block-jit "$TMP/err")"
fi

cat > "$TMP/a3_err.bx" <<'BX'
letx z: 0
letx x: 1
if x |> 0: [
    exit(10 / z)
]
write("after", x)
BX
BLOOMX_JIT_BLOCK_STATS=1 "$BIN" "$TMP/a3_err.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 1 ] && [ ! -s "$TMP/out" ] && err_has "runtime:4:13" \
   && err_has "division by zero" \
   && grep -q "block-jit: entries=1 native=0 errors=1 fallback=0 compiled=1" "$TMP/err"; then
    ok "A3: an erroring exit code expression reports the VM position and exit code"
else
    bad "A3 exit code error" "rc=$rc out: $(cat "$TMP/out" | tr '\n' '|') stderr: $(sed 's/\x1b\[[0-9;]*m//g' "$TMP/err" | grep -E -- '-->|block-jit' | tr '\n' ' ')"
fi

cat > "$TMP/a3_nonint.bx" <<'BX'
letx x: 1
if x |> 0: [
    exit(2.5)
]
write("after", x)
BX
BLOOMX_JIT_BLOCK_STATS=1 "$BIN" "$TMP/a3_nonint.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 1 ] && [ ! -s "$TMP/out" ] && err_has "exit code must be an integer" \
   && grep -q "block-jit: entries=1 native=0 errors=0 fallback=1 compiled=0" "$TMP/err"; then
    ok "A3: a non-int exit code declines the block to the VM error"
else
    bad "A3 non-int exit code" "rc=$rc out: $(cat "$TMP/out" | tr '\n' '|') stderr: $(sed 's/\x1b\[[0-9;]*m//g' "$TMP/err" | grep -E -- 'error|-->|block-jit' | head -3 | tr '\n' ' ')"
fi

cat > "$TMP/a3_not_taken.bx" <<'BX'
letx x: -1
letx s: 3
if x |> 0: [
    exit(8)
]
s = s * 4
write("after", s)
BX
BLOOMX_JIT_BLOCK_STATS=1 "$BIN" "$TMP/a3_not_taken.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^after 12$" \
   && grep -q "block-jit: entries=1 native=1 errors=0 fallback=0 compiled=1" "$TMP/err"; then
    ok "A3: an exit in a branch that is not taken leaves the block native"
else
    bad "A3 exit not taken" "rc=$rc out: $(cat "$TMP/out" | tr '\n' '|') stderr: $(grep block-jit "$TMP/err")"
fi

# A3 torture example: dead-branch exits in blocks run native; reachable
# non-int codes decline to the VM and are caught by the example's try blocks.
if BLOOMX_JIT_BLOCK_STATS=1 "$BIN" "$ROOT/examples/05-torture/test_jit_block_exit.bx" >"$TMP/out" 2>"$TMP/err" \
   && out_has "^dead_shapes 9 8$" && out_has "^letx_dead 16 5$" \
   && out_has "^div_dead 6 4$" \
   && out_has "^nonint_float 3 exit code must be an integer$" \
   && out_has "^nonint_string 1 exit code must be an integer$" \
   && out_has "^nonint_boolcmp 1 exit code must be an integer$" \
   && out_has "^div_caught 0 division by zero$" \
   && grep -q "block-jit: entries=6 native=3 errors=1 fallback=2 compiled=4" "$TMP/err"; then
    ok "A3: block exit torture example runs native with the expected fallbacks"
else
    bad "A3 block exit torture example" "rc=$? out: $(cat "$TMP/out" | tr '\n' '|') stderr: $(grep -E 'block-jit' "$TMP/err" | tr '\n' ' ')"
fi

# ── A4 (item 7): non-numeric truthiness in an `if` condition ─────────────────
# A condition tested only for truthiness may be a string local (the catch
# variable) or a list variable/parameter: the native code applies the VM's
# value_truthy rules (non-empty string, list len > 0) and `not` of either.
# Other uses (comparisons, arithmetic) and empty/mixed lists still decline.
cat > "$TMP/a4_catch.bx" <<'BX'
letx i: 0
letx s: 0
cycle while i <| 3: [
    i = i + 1
    try: [ s = s + 10 / (i - 2) ] catch e: [
        if e: [ s = s + 100 ] else: [ s = s + 1 ]
        if not e: [ s = s + 1000 ]
    ]
]
write("catch", s)
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/a4_catch.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^catch 100$" \
   && grep -q "loop-jit: entries=1 native=1 errors=0 fallback=0 compiled=1" "$TMP/err"; then
    ok "A4: a string catch variable drives if/if not natively in a loop"
else
    bad "A4 catch variable truthiness" "rc=$rc out: $(cat "$TMP/out" | tr '\n' '|') stderr: $(grep loop-jit "$TMP/err")"
fi

cat > "$TMP/a4_looplist.bx" <<'BX'
letx xs: /[4, 5]
letx i: 0
letx s: 0
cycle while i <| 2: [
    i = i + 1
    if xs: [ s = s + xs[0] ] else: [ s = s + 99 ]
    if not xs: [ s = s + 1000 ]
    if xs: [ s = s + 1 ] elif i == 9: [ s = s + 500 ] else: [ s = s + 7 ]
]
write("looplist", s)
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/a4_looplist.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^looplist 10$" \
   && grep -q "loop-jit: entries=1 native=1 errors=0 fallback=0 compiled=1" "$TMP/err"; then
    ok "A4: a list variable drives if/elif/if not natively in a loop"
else
    bad "A4 list variable truthiness" "rc=$rc out: $(cat "$TMP/out" | tr '\n' '|') stderr: $(grep loop-jit "$TMP/err")"
fi

cat > "$TMP/a4_funclist.bx" <<'BX'
func fl(xs: list, n: int) -> int: [
    letx s: 0
    if xs: [ s = s + 1 ] else: [ s = s + 50 ]
    if not xs: [ s = s + 100 ]
    cycle n: [ if xs: [ s = s + xs[0] ] else: [ s = s + 7 ] ]
    <~ s
]
letx a: /[4, 5]
letx b: /[]
write("funclist", fl(a, 2), fl(b, 2))
BX
BLOOMX_JIT_FUNC_STATS=1 "$BIN" "$TMP/a4_funclist.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^funclist 9 164$" \
   && grep -q "func-jit: entries=2 native=1 errors=0 fallback=1 compiled=1" "$TMP/err"; then
    ok "A4: a list parameter drives if/if not natively in a function body"
else
    bad "A4 list parameter truthiness" "rc=$rc out: $(cat "$TMP/out" | tr '\n' '|') stderr: $(grep func-jit "$TMP/err")"
fi

cat > "$TMP/a4_empty.bx" <<'BX'
letx xs: /[]
letx i: 0
letx s: 0
cycle while i <| 2: [
    i = i + 1
    if xs: [ s = s + 1 ] else: [ s = s + 10 ]
    if not xs: [ s = s + 100 ]
]
write("emptylist", s)
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/a4_empty.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^emptylist 220$" \
   && grep -q "loop-jit: entries=1 native=0 errors=0 fallback=1 compiled=0" "$TMP/err"; then
    ok "A4: an empty list declines the loop and the VM evaluates the same conditions"
else
    bad "A4 empty list fallback" "rc=$rc out: $(cat "$TMP/out" | tr '\n' '|') stderr: $(grep loop-jit "$TMP/err")"
fi

cat > "$TMP/a4_strcmp.bx" <<'BX'
letx i: 0
letx s: 0
cycle while i <| 2: [
    i = i + 1
    try: [ s = s + 1 / (i - 1) ] catch e: [
        if e == "x": [ s = s + 100 ] else: [ s = s + 5 ]
    ]
]
write("strcmp", s)
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/a4_strcmp.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^strcmp 6$" \
   && grep -q "loop-jit: entries=1 native=0 errors=0 fallback=1 compiled=0" "$TMP/err"; then
    ok "A4: a string comparison still declines the loop to the VM"
else
    bad "A4 string comparison decline" "rc=$rc out: $(cat "$TMP/out" | tr '\n' '|') stderr: $(grep loop-jit "$TMP/err")"
fi

if BLOOMX_JIT_LOOP_STATS=1 BLOOMX_JIT_FUNC_STATS=1 "$BIN" "$ROOT/examples/05-torture/test_jit_truthy_cond.bx" >"$TMP/out" 2>"$TMP/err" \
   && out_has "^catch_truthy 100$" && out_has "^loop_list 10$" \
   && out_has "^empty_list 220$" && out_has "^func_list 9 164$" \
   && out_has "^func_flist 3$" && out_has "^str_cmp_decl 6$" \
   && out_has "^notnot 3$" \
   && grep -q "loop-jit: entries=5 native=2 errors=0 fallback=3 compiled=2" "$TMP/err" \
   && grep -q "func-jit: entries=4 native=3 errors=0 fallback=1 compiled=3" "$TMP/err"; then
    ok "A4: truthy-condition torture example runs native with the expected fallbacks"
else
    bad "A4 truthy-condition torture example" "rc=$? out: $(cat "$TMP/out" | tr '\n' '|') stderr: $(grep -E 'loop-jit|func-jit' "$TMP/err" | tr '\n' ' ')"
fi

# ── A5: hot int locals in callee-saved registers (r12-r15) ──────────────────
# Loop, block and function sites keep their four hottest int variables in
# r12-r15 (saved/restored by the prologue/epilogue, spilled to the frame
# before env writeback).  The torture example covers calls, break, try/catch,
# a function body with an inner loop, a top-level if block and edge values.
if BLOOMX_JIT_LOOP_STATS=1 BLOOMX_JIT_FUNC_STATS=1 BLOOMX_JIT_BLOCK_STATS=1 \
   "$BIN" "$ROOT/examples/05-torture/test_jit_reg_alloc.bx" >"$TMP/out" 2>"$TMP/err" \
   && out_has "^loop 1000 500501 1002 2003 502500$" \
   && out_has "^call 50 160 161 8700$" \
   && out_has "^break 7 28 7$" \
   && out_has "^catch 8 82 37$" \
   && out_has "^func 5 395$" \
   && out_has "^block 24 6$" \
   && out_has "^edge 9223372036854775797 -9223372036854775797 3$" \
   && grep -q "loop-jit: entries=6 native=5 errors=0 fallback=1 compiled=5" "$TMP/err" \
   && grep -q "func-jit: entries=5 native=5 errors=0 fallback=0 compiled=1" "$TMP/err" \
   && grep -q "block-jit: entries=1 native=1 errors=0 fallback=0 compiled=1" "$TMP/err"; then
    ok "A5: register-allocated locals match the VM across calls, break, catch, function and block sites"
else
    bad "A5 register-allocation torture example" "rc=$? out: $(cat "$TMP/out" | tr '\n' '|') stderr: $(grep -E 'jit:' "$TMP/err" | tr '\n' ' ')"
fi

# An error raised inside a loop with allocated locals still reports the same
# message/line/column; the loop returns status 1 to the VM's top-level catch
# and the env writeback (registers spilled to their frame slots) holds the
# values assigned before the failing statement.
cat > "$TMP/a5_err.bx" <<'BX'
letx i: 0
letx a: 1
letx b: 2
letx c: 3
letx s: 0
try: [
    cycle while i <| 100: [
        i = i + 1
        a = a + 1
        b = b + i
        c = c + 2
        s = s + b
        if i == 5: [ s = s + 9223372036854775807 ]
    ]
] catch e: [ write("caught", i, a, b, c, s) ]
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/a5_err.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^caught 5 6 17 13 45$" \
   && grep -q "loop-jit: entries=1 native=0 errors=1 fallback=0 compiled=1" "$TMP/err"; then
    ok "A5: a caught overflow in a register-allocated loop writes the env back exactly"
else
    bad "A5 register-allocated loop writeback on error" "rc=$rc out: $(cat "$TMP/out" | tr '\n' '|') stderr: $(grep loop-jit "$TMP/err")"
fi

# ── A6: small leaf callees inlined into function bodies ─────────────────────
# A function site expands small closed leaf callees in place; bigger callees,
# helpers with control flow / bool args and recursion stay native calls.
if BLOOMX_JIT_FUNC_STATS=1 "$BIN" "$ROOT/examples/05-torture/test_jit_func_inline.bx" >"$TMP/out" 2>"$TMP/err" \
   && out_has "^inline 4 22 0$" && out_has "^ok -99$" \
   && out_has "^caught division by zero$" && out_has "^rebind 3006 24$" \
   && out_has "^mixed 306 16\.0 16$" && out_has "^fib 610$" \
   && grep -q "func-jit: entries=28 native=24 errors=1 fallback=3 compiled=8" "$TMP/err"; then
    ok "A6: inlined leaf callees, error line/column and rebound-callee fallback match the VM"
else
    bad "A6 function-inline torture example" "rc=$? out: $(cat "$TMP/out" | tr '\n' '|') stderr: $(grep -E 'jit:' "$TMP/err" | tr '\n' ' ')"
fi

# An uncaught error inside an inlined callee keeps the callee's source line
# and column, and a helper rebound between two calls makes the cached body
# fall back to the VM for the new binding.
cat > "$TMP/a6_err.bx" <<'BX'
func zap(a: int, b: int) -> int: [ <~ (a * 10) / b ]
func mid(x: int) -> int: [
    letx q: zap(x, x - 3)
    <~ q + 1
]
write(mid(3))
BX
BLOOMX_JIT_FUNC_STATS=1 "$BIN" "$TMP/a6_err.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 1 ] && err_has "runtime:1:48" && err_has "division by zero" \
   && grep -q "func-jit: entries=1 native=0 errors=1 fallback=0 compiled=1" "$TMP/err"; then
    ok "A6: an uncaught error in an inlined callee reports the callee line:column"
else
    bad "A6 inlined callee error position" "rc=$rc $(sed 's/\x1b\[[0-9;]*m//g' "$TMP/err" | grep -E -- '-->|func-jit' | head -3)"
fi

cat > "$TMP/a6_rebind.bx" <<'BX'
func rk(x: int) -> int: [ <~ x + 1000 ]
func ruse(x: int) -> int: [ <~ rk(x) * 2 + 1 ]
letx j: 0
letx t: 0
cycle while j <| 2: [
    try: [
        t = t + ruse(j)
        t = t + "x"
    ] catch e: [ t = t + 0 ]
    j = j + 1
]
write("a", t)
func rk(x: int) -> int: [ <~ x * 7 ]
letx k: 0
cycle while k <| 2: [
    try: [
        t = t + ruse(k)
        t = t + "x"
    ] catch e: [ t = t + 0 ]
    k = k + 1
]
write("b", t)
BX
BLOOMX_JIT_FUNC_STATS=1 "$BIN" "$TMP/a6_rebind.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^a 4004$" && out_has "^b 4020$" \
   && grep -q "func-jit: entries=6 native=4 errors=0 fallback=2 compiled=2" "$TMP/err"; then
    ok "A6: a callee rebound after native entries falls back to the VM"
else
    bad "A6 rebound-callee fallback" "rc=$rc out: $(cat "$TMP/out" | tr '\n' '|') stderr: $(grep func-jit "$TMP/err")"
fi

# ── A7: more native builtins (num.log/exp/sigmoid/tanh/relu, bool, len) ──────
# num.log/exp/sigmoid/tanh/relu on int/float arguments, bool(x) (number, bool,
# catch-variable string, list) and len(list var/param) run natively; every
# other argument still declines to the VM.
if BLOOMX_JIT_LOOP_STATS=1 BLOOMX_JIT_FUNC_STATS=1 \
   "$BIN" "$ROOT/examples/05-torture/test_jit_builtins.bx" >"$TMP/out" 2>"$TMP/err" \
   && out_has "^math 64.812970186334454 18$" \
   && out_has "^logerr -1.2082405307719448 3$" \
   && out_has "^bool 1237$" \
   && out_has "^lenloop 39$" \
   && out_has "^lenfunc 67 8$" \
   && out_has "^fsum 7.3641756273742551$" \
   && out_has "^caught division by zero$" \
   && grep -q "loop-jit: entries=4 native=3 errors=0 fallback=1 compiled=3" "$TMP/err" \
   && grep -q "func-jit: entries=3 native=3 errors=0 fallback=0 compiled=2" "$TMP/err"; then
    ok "A7: num.log/exp/sigmoid/tanh/relu, bool() and len() match the VM natively"
else
    bad "A7 native-builtins torture example" "rc=$? out: $(cat "$TMP/out" | tr '\n' '|') stderr: $(grep -E 'jit:' "$TMP/err" | tr '\n' ' ')"
fi

# An uncaught num.log() domain error in a native loop reports the VM's exact
# message and line:column (the offending value formatted with %g).
cat > "$TMP/a7_log.bx" <<'BX'
letx i: 0
letx s: 0.0
cycle while i <| 5: [
    s = s + num.log(float(i) - 1.0)
    i = i + 1
]
write(s)
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/a7_log.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 1 ] && err_has "runtime:4:13" \
   && err_has "num.log() requires x > 0, got -1" \
   && grep -q "loop-jit: entries=1 native=0 errors=1 fallback=0 compiled=1" "$TMP/err"; then
    ok "A7: num.log() domain error reports the VM message and line:column"
else
    bad "A7 num.log domain error" "rc=$rc $(sed 's/\x1b\[[0-9;]*m//g' "$TMP/err" | grep -E -- '-->|requires|loop-jit' | head -3)"
fi

# len() of a string (the catch variable) is not compiled: the loop declines
# and the VM computes the same character counts.
cat > "$TMP/a7_slen.bx" <<'BX'
letx i: 0
letx n: 0
cycle while i <| 4: [
    try: [
        letx q: 1 / (i - 2)
        i = i + 1
    ] catch e: [
        n = n + len(e) + str.len(e)
        i = i + 1
    ]
]
write("slen", n)
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/a7_slen.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^slen 32$" \
   && grep -q "loop-jit: entries=1 native=0 errors=0 fallback=1 compiled=0" "$TMP/err"; then
    ok "A7: len() of a string still declines to the VM with the same result"
else
    bad "A7 string len decline" "rc=$rc out: $(cat "$TMP/out" | tr '\n' '|') stderr: $(grep loop-jit "$TMP/err")"
fi

# ── Float arithmetic and float comparisons in native loop bodies ────────────
# Float variables in the condition and float arithmetic/comparisons in the
# body must run natively (JIT_LOOP) and match the VM's IEEE results.
cat > "$TMP/fl_while.bx" <<'BX'
letx x: 0.0
letx y: 3.0
letx n: 0
letx s: 0.0
cycle while x <| y: [
    s = s + x * 2.0 - (-x)
    if x <= 1.0: [
        n = n + 1
    ] elif x >= 2.5: [
        n = n + 10
    ] else: [
        n = n + 100
    ]
    x = x + 0.5
]
write(n, s, x)
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/fl_while.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^213 22.5 3.0$" \
   && grep -q "loop-jit: entries=1 native=1 errors=0 fallback=0 compiled=1" "$TMP/err"; then
    ok "float while condition + float arithmetic/comparisons run natively"
else
    bad "float loop native" "rc=$rc out: $(cat "$TMP/out" | tr '\n' '|') stderr: $(grep loop-jit "$TMP/err")"
fi

cat > "$TMP/fl_mixed.bx" <<'BX'
letx f: 0.0
letx i: 0
letx n: 0
cycle while f <| 4: [
    f = f + 1.5
    n = n + 1
]
cycle while i <| 5.5: [
    i = i + 1
    n = n + 10
]
write(n, f, i)
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/fl_mixed.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^63 4.5 6$" \
   && grep -q "loop-jit: entries=2 native=2 errors=0 fallback=0 compiled=2" "$TMP/err"; then
    ok "mixed int/float loop conditions run natively"
else
    bad "mixed int/float loop conditions" "rc=$rc out: $(cat "$TMP/out" | tr '\n' '|') stderr: $(grep loop-jit "$TMP/err")"
fi

# The full float loop example (all six comparisons, NaN, -0.0, each, times,
# builtins, loop in function): every loop must be native, zero errors.
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$ROOT/examples/05-torture/test_jit_loop_float.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^jit loop float: OK$" \
   && grep -q "loop-jit: entries=19 native=19 errors=0 fallback=0 compiled=19" "$TMP/err"; then
    ok "test_jit_loop_float.bx: all 19 float loops run natively"
else
    bad "test_jit_loop_float.bx native" "rc=$rc out: $(cat "$TMP/out" | tr '\n' '|') stderr: $(grep loop-jit "$TMP/err")"
fi

# ── Runtime caret column ────────────────────────────────────────────────────
cat > "$TMP/col_add.bx" <<'BX'
letx x: 1
letx y: x + "a"
BX
"$BIN" "$TMP/col_add.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -ne 0 ] && err_has "runtime:2:11" && err_has "type mismatch in binary operation"; then
    ok "runtime type mismatch reports the column of the operator"
else
    bad "runtime column (binary)" "rc=$rc $(sed 's/\x1b\[[0-9;]*m//g' "$TMP/err" | grep -- '-->' | head -2)"
fi

cat > "$TMP/col_idx.bx" <<'BX'
letx a: /[1, 2]
write(a[9])
BX
"$BIN" "$TMP/col_idx.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -ne 0 ] && err_has "runtime:2:8" && err_has "index out of range"; then
    ok "runtime index error reports the column of the index expression"
else
    bad "runtime column (index)" "rc=$rc $(sed 's/\x1b\[[0-9;]*m//g' "$TMP/err" | grep -- '-->' | head -2)"
fi

cat > "$TMP/col_fail.bx" <<'BX'
letx a: 1
assert(a == 2)
BX
"$BIN" "$TMP/col_fail.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -ne 0 ] && err_has "runtime:2:1" && err_has "assertion failed"; then
    ok "assert failure points at the assert call"
else
    bad "runtime column (assert)" "rc=$rc $(sed 's/\x1b\[[0-9;]*m//g' "$TMP/err" | grep -- '-->' | head -2)"
fi

# ── and/or deciding operand, not precedence ─────────────────────────────────
"$BIN" -e 'write(str(0 or "x") + " " + str("a" and "b"))' >"$TMP/out" 2>"$TMP/err"
if [ "$(cat "$TMP/out")" = "x b" ]; then
    ok "and/or return the deciding operand"
else
    bad "and/or operand result" "got: $(cat "$TMP/out") $(cat "$TMP/err")"
fi

"$BIN" -e 'write(str(not 2 == 1))' >"$TMP/out" 2>"$TMP/err"
if [ "$(cat "$TMP/out")" = "true" ]; then
    ok "not binds looser than comparisons"
else
    bad "not precedence" "got: $(cat "$TMP/out") $(cat "$TMP/err")"
fi

# ── equality across types, chained comparisons, str.fmt, preloaded list ─────
"$BIN" -e 'write(1 == "1", true == 1, none != 0, 1 == 1.0)' >"$TMP/out" 2>"$TMP/err"
if [ "$(cat "$TMP/out")" = "false false true true" ]; then
    ok "== / != across unrelated types return false / true without raising"
else
    bad "equality across types" "got: $(cat "$TMP/out") $(cat "$TMP/err")"
fi

cat > "$TMP/chained.bx" <<'BX'
letx a: 1
letx b: 2
letx c: 3
if a <| b <| c: [ write("no") ]
BX
"$BIN" "$TMP/chained.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -ne 0 ] && err_has "cannot be chained" && out_lacks "no"; then
    ok "chained comparisons are a compile error"
else
    bad "chained comparisons" "rc=$rc out: $(cat "$TMP/out") $(sed 's/\x1b\[[0-9;]*m//g' "$TMP/err" | head -2)"
fi

"$BIN" -e 'write(str.fmt("{1} before {0} {}", /["a", "b"]))' >"$TMP/out" 2>"$TMP/err"
if [ "$(cat "$TMP/out")" = "b before a a" ]; then
    ok "str.fmt fills {N} and {} placeholders"
else
    bad "str.fmt" "got: $(cat "$TMP/out") $(cat "$TMP/err")"
fi

BLOOMX_JIT_FUNC_STATS=1 "$BIN" "$ROOT/examples/05-torture/test_jit_trailing_switch_if.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^10 20 30$" && out_has "^1 2$" && out_has "^4950$" \
   && grep -q "func-jit: entries=6 native=6 errors=0 fallback=0 compiled=3" "$TMP/err"; then
    ok "functions ending in switch / if-else with returns compile natively"
else
    bad "trailing switch/if native" "rc=$rc out: $(cat "$TMP/out" | tr '\n' '|') stderr: $(grep func-jit "$TMP/err")"
fi

"$BIN" "$ROOT/examples/03-stdlib/test_preload_list.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^preloaded list helpers ok$"; then
    ok "list helpers are preloaded; repeated resonate list is a no-op; conflicts are catchable"
else
    bad "preloaded list helpers" "rc=$rc out: $(cat "$TMP/out") stderr: $(sed 's/\x1b\[[0-9;]*m//g' "$TMP/err" | head -4)"
fi

# ── lazy list helpers, -e / REPL, str.repeat ceiling ────────────────────────
cat > "$TMP/lazy_probe.bx" <<'BX'
probe *
BX
"$BIN" "$TMP/lazy_probe.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "scope dump" && out_lacks "sum" && out_lacks "filter"; then
    ok "list helpers are not loaded when a script never references one"
else
    bad "lazy list helpers (unused)" "rc=$rc out: $(cat "$TMP/out" | head -6)"
fi

cat > "$TMP/lazy_probe2.bx" <<'BX'
write(sum(/[1, 2, 3]))
probe *
BX
"$BIN" "$TMP/lazy_probe2.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && out_has "^6$" && out_has "sum " && out_has "filter "; then
    ok "referencing sum loads the list helpers into the script environment"
else
    bad "lazy list helpers (used)" "rc=$rc out: $(cat "$TMP/out" | head -8)"
fi

"$BIN" -e 'write(sum(/[1, 2, 3]))' >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && [ "$(cat "$TMP/out")" = "6" ]; then
    ok "-e gets the list helpers on first use"
else
    bad "-e list helper" "rc=$rc out: $(cat "$TMP/out") stderr: $(sed 's/\x1b\[[0-9;]*m//g' "$TMP/err" | head -3)"
fi

printf 'write(sum(/[1, 2, 3]))\nexit()\n' | timeout 10 "$BIN" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && grep -q "6" "$TMP/out"; then
    ok "the REPL gets the list helpers on first use"
else
    bad "REPL list helper" "rc=$rc out: $(cat "$TMP/out" | tr '\n' '|') stderr: $(sed 's/\x1b\[[0-9;]*m//g' "$TMP/err" | head -3)"
fi

cat > "$TMP/lazy_shadow.bx" <<'BX'
letx sum: 5
write(sum, filter(/[1, 2, 3, 4], func(x) -> any: [ <~ x |> 2 ]))
BX
"$BIN" "$TMP/lazy_shadow.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && [ "$(cat "$TMP/out")" = "5 [3, 4]" ]; then
    ok "a user definition of a helper name shadows it during lazy load"
else
    bad "lazy helper shadow" "rc=$rc out: $(cat "$TMP/out") stderr: $(sed 's/\x1b\[[0-9;]*m//g' "$TMP/err" | head -3)"
fi

cat > "$TMP/lazylib.bx" <<'BX'
func double_all(xs: list) -> list: [ <~ map(xs, func(x) -> any: [ <~ x * 2 ]) ]
BX
cat > "$TMP/lazymain.bx" <<'BX'
resonate "lazylib.bx"
write(double_all(/[1, 2]))
BX
"$BIN" "$TMP/lazymain.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && [ "$(cat "$TMP/out")" = "[2, 4]" ]; then
    ok "a resonated module gets the list helpers on first use"
else
    bad "lazy helper in module" "rc=$rc out: $(cat "$TMP/out") stderr: $(sed 's/\x1b\[[0-9;]*m//g' "$TMP/err" | head -3)"
fi

# str.repeat keeps its own fixed 64 MB ceiling even when the general
# allocation limit is raised; a lower general limit still applies.
BLOOMX_MAX_ALLOC_MB=2048 "$BIN" -e 'letx s: str.repeat("x", 70000000)' >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -ne 0 ] && err_has "limit is 64 MB"; then
    ok "str.repeat keeps its fixed 64 MB ceiling when BLOOMX_MAX_ALLOC_MB is raised"
else
    bad "str.repeat 64 MB ceiling" "rc=$rc out: $(cat "$TMP/out") stderr: $(sed 's/\x1b\[[0-9;]*m//g' "$TMP/err" | head -2)"
fi

"$BIN" -e 'write(str.len(str.repeat("x", 20000000)))' >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && [ "$(cat "$TMP/out")" = "20000000" ]; then
    ok "str.repeat still allows results under 64 MB"
else
    bad "str.repeat under 64 MB" "rc=$rc out: $(cat "$TMP/out") stderr: $(sed 's/\x1b\[[0-9;]*m//g' "$TMP/err" | head -2)"
fi

BLOOMX_MAX_ALLOC_MB=1 "$BIN" -e 'letx s: str.repeat("x", 2000000)' >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -ne 0 ] && err_has "limit is 1 MB"; then
    ok "a lower BLOOMX_MAX_ALLOC_MB still applies to str.repeat allocations"
else
    bad "str.repeat lower general limit" "rc=$rc out: $(cat "$TMP/out") stderr: $(sed 's/\x1b\[[0-9;]*m//g' "$TMP/err" | head -2)"
fi


# ── SJIT Stage 1: string functions run natively, stats, deopt, errors ────────
cat > "$TMP/sjit_fn.bx" <<'BX'
func greet(name) -> str: [
    letx out: "Hi "
    out = out + str.upper(name)
    if str.len(name) |> 2: [
        out = out + "!"
    ]
    <~ out
]
func rep(s, n) -> str: [ <~ str.repeat(s, n) ]
write(greet("al"))
write(greet("a"))
try: [ write(rep("ab", -1)) ] catch e: [ write("e: " + str.from(e)) ]
write(rep("ab", 2))
BX
"$BIN" "$TMP/sjit_fn.bx" >"$TMP/sj_plain.out" 2>"$TMP/sj_plain.err"; plain_rc=$?
BLOOMX_SJIT=1 BLOOMX_SJIT_STATS=1 "$BIN" "$TMP/sjit_fn.bx" >"$TMP/sj_on.out" 2>"$TMP/sj_on.err"; on_rc=$?
BLOOMX_SJIT=0 BLOOMX_SJIT_STATS=1 "$BIN" "$TMP/sjit_fn.bx" >"$TMP/sj_off.out" 2>"$TMP/sj_off.err"; off_rc=$?
STATS_LINE="$(grep '^sjit:' "$TMP/sj_on.err" | tail -1)"
echo "$STATS_LINE" > "$TMP/stats_vals"
# outputs identical with SJIT on/off (stats line stripped from stderr)
sed '/^sjit:/d' "$TMP/sj_on.err" > "$TMP/sj_on.err2"
sed '/^sjit:/d' "$TMP/sj_off.err" > "$TMP/sj_off.err2"
if [ "$plain_rc" -eq "$on_rc" ] && [ "$plain_rc" -eq "$off_rc" ] \
   && cmp -s "$TMP/sj_plain.out" "$TMP/sj_on.out" \
   && cmp -s "$TMP/sj_plain.out" "$TMP/sj_off.out" \
   && cmp -s "$TMP/sj_plain.err" "$TMP/sj_on.err2" \
   && cmp -s "$TMP/sj_plain.err" "$TMP/sj_off.err2"; then
    ok "SJIT=1 output and errors identical to plain run"
else
    bad "SJIT output parity" "plain=$plain_rc on=$on_rc off=$off_rc"
fi
ENT="$(sed -n 's/.*entries=\([0-9]*\).*/\1/p' "$TMP/stats_vals")"
NAT="$(sed -n 's/.*native=\([0-9]*\).*/\1/p' "$TMP/stats_vals")"
ERR="$(sed -n 's/.* errors=\([0-9]*\).*/\1/p' "$TMP/stats_vals")"
CMP="$(sed -n 's/.*compiled=\([0-9]*\).*/\1/p' "$TMP/stats_vals")"
if [ -n "$NAT" ] && [ "$NAT" -gt 0 ] && [ "$ERR" = "1" ] && [ "$CMP" = "2" ] \
   && [ "$ENT" = "$((NAT + ERR))" ]; then
    ok "SJIT stats report native>0, one native error, two specs ($STATS_LINE)"
else
    bad "SJIT stats" "$STATS_LINE"
fi
# Deopt after a specialization exists (unsupported arg type: list)
cat > "$TMP/sjit_deopt.bx" <<'BX'
func f(s, n) -> str: [ <~ str.repeat(s, n) ]
write(f("a", 2))
try: [ write(f("b", /[1, 2])) ] catch e: [ write("typed-error") ]
BX
BLOOMX_SJIT=1 BLOOMX_SJIT_STATS=1 "$BIN" "$TMP/sjit_deopt.bx" >"$TMP/sj_d.out" 2>"$TMP/sj_d.err"; d_rc=$?
DLINE="$(grep '^sjit:' "$TMP/sj_d.err" | tail -1)"
if [ "$d_rc" -eq 0 ] && echo "$DLINE" | grep -q "entries=2 native=1 deopt=1 errors=0 declined=0 compiled=1"; then
    ok "SJIT entry guard counts unsupported type as deopt ($DLINE)"
else
    bad "SJIT deopt counter" "rc=$d_rc $DLINE"
fi
# Markers: --debug shows indexed site with BLOOMX_SJIT=1, none by default
BLOOMX_SJIT=1 "$BIN" --debug "$TMP/sjit_fn.bx" >"$TMP/sj_dbg.txt" 2>&1
if grep -q "SJIT_FUNC .*site\[0\] func:strings" "$TMP/sj_dbg.txt"; then
    ok "SJIT --debug labels the indexed function site"
else
    bad "SJIT --debug marker" "$(grep SJIT "$TMP/sj_dbg.txt" | head -2)"
fi
"$BIN" --debug "$TMP/sjit_fn.bx" >"$TMP/sj_dbg0.txt" 2>&1
if grep -q " SJIT" "$TMP/sj_dbg0.txt"; then
    bad "SJIT markers without BLOOMX_SJIT" "markers present by default"
else
    ok "no SJIT markers when BLOOMX_SJIT is unset"
fi
# Stage 3: list function parity, stats, uncaught error parity, list label
cat > "$TMP/sjit_list.bx" <<'BX'
func work(tag) -> str: [
    letx a: /[3, 1, 2]
    letx b: a
    list.push(b, 4)
    list.sort(b)
    letx p: list.pop(a)
    <~ str.join(a, ",") + ":" + str.join(b, ",") + ":" + str.from(p)
]
write(work("t"))
write(work("u"))
BX
"$BIN" "$TMP/sjit_list.bx" >"$TMP/sl_plain.out" 2>"$TMP/sl_plain.err"; sl_prc=$?
BLOOMX_SJIT=1 BLOOMX_SJIT_STATS=1 "$BIN" "$TMP/sjit_list.bx" >"$TMP/sl_on.out" 2>"$TMP/sl_on.err"; sl_orc=$?
sed '/^sjit: /d' "$TMP/sl_on.err" > "$TMP/sl_on.err2"
LLINE="$(grep '^sjit:' "$TMP/sl_on.err" | tail -1)"
if [ "$sl_prc" -eq 0 ] && [ "$sl_orc" -eq 0 ] \
   && cmp -s "$TMP/sl_plain.out" "$TMP/sl_on.out" \
   && cmp -s "$TMP/sl_plain.err" "$TMP/sl_on.err2" \
   && echo "$LLINE" | grep -q "entries=2 native=2 deopt=0 errors=0 declined=0 compiled=1"; then
    ok "SJIT list function parity and stats ($LLINE)"
else
    bad "SJIT list parity/stats" "plain=$sl_prc on=$sl_orc $LLINE"
fi
cat > "$TMP/sjit_list_err.bx" <<'BX'
func bad(s, i) -> int: [
    letx a: /[10, 20]
    <~ a[i]
]
write(bad("t", 1))
write(bad("t", 7))
BX
"$BIN" "$TMP/sjit_list_err.bx" >"$TMP/sle_plain.out" 2>"$TMP/sle_plain.err"; sle_prc=$?
BLOOMX_SJIT=1 BLOOMX_SJIT_STATS=1 "$BIN" "$TMP/sjit_list_err.bx" >"$TMP/sle_on.out" 2>"$TMP/sle_on.err"; sle_orc=$?
sed '/^sjit: /d' "$TMP/sle_on.err" > "$TMP/sle_on.err2"
if [ "$sle_prc" -eq "$sle_orc" ] && [ "$sle_prc" -ne 0 ] \
   && cmp -s "$TMP/sle_plain.out" "$TMP/sle_on.out" \
   && cmp -s "$TMP/sle_plain.err" "$TMP/sle_on.err2"; then
    ok "SJIT list uncaught error parity (rc=$sle_orc)"
else
    bad "SJIT list uncaught error parity" "plain=$sle_prc on=$sle_orc"
fi
BLOOMX_SJIT=1 "$BIN" --debug "$TMP/sjit_list.bx" >"$TMP/sl_dbg.txt" 2>&1
if grep -q "func:strings+lists" "$TMP/sl_dbg.txt"; then
    ok "SJIT --debug labels a list site func:strings+lists"
else
    bad "SJIT --debug list label" "$(grep SJIT "$TMP/sl_dbg.txt" | head -2)"
fi
# Stage 4: map function parity, stats, labels, uncaught error parity
cat > "$TMP/sjit_map.bx" <<'BX'
func mix(tag) -> str: [
    letx m: #{"a": 1, "b": 2}
    letx n: m
    n["c"] = 3
    map.del(m, "b")
    m["b"] = 9
    <~ str.from(m["a"]) + ":" + str.from(m["b"]) + ":" + str.from(n["c"]) + ":" + str.from(map.get(m, "b")) + ":" + str.from(map.has(n, "c")) + ":" + str.from(map.len(m)) + ":" + str.from(len(n))
]
write(mix("t"))
write(mix("u"))
BX
"$BIN" "$TMP/sjit_map.bx" >"$TMP/sm_plain.out" 2>"$TMP/sm_plain.err"; sm_prc=$?
BLOOMX_SJIT=1 BLOOMX_SJIT_STATS=1 "$BIN" "$TMP/sjit_map.bx" >"$TMP/sm_on.out" 2>"$TMP/sm_on.err"; sm_orc=$?
sed '/^sjit: /d' "$TMP/sm_on.err" > "$TMP/sm_on.err2"
MLINE="$(grep '^sjit:' "$TMP/sm_on.err" | tail -1)"
if [ "$sm_prc" -eq 0 ] && [ "$sm_orc" -eq 0 ] \
   && cmp -s "$TMP/sm_plain.out" "$TMP/sm_on.out" \
   && cmp -s "$TMP/sm_plain.err" "$TMP/sm_on.err2" \
   && echo "$MLINE" | grep -q "entries=2 native=2 deopt=0 errors=0 declined=0 compiled=1"; then
    ok "SJIT map function parity and stats ($MLINE)"
else
    bad "SJIT map parity/stats" "plain=$sm_prc on=$sm_orc $MLINE"
fi
BLOOMX_SJIT=1 "$BIN" --debug "$TMP/sjit_map.bx" >"$TMP/sm_dbg.txt" 2>&1
if grep -q "func:strings+maps" "$TMP/sm_dbg.txt"; then
    ok "SJIT --debug labels a map site func:strings+maps"
else
    bad "SJIT --debug map label" "$(grep SJIT "$TMP/sm_dbg.txt" | head -2)"
fi
cat > "$TMP/sjit_map_both.bx" <<'BX'
func both(tag) -> str: [
    letx m: #{"b": 2, "a": 1}
    letx ks: map.keys(m)
    list.sort(ks)
    <~ str.join(ks, ",") + ":" + str.join(map.vals(m), ",")
]
write(both("t"))
BX
BLOOMX_SJIT=1 BLOOMX_SJIT_STATS=1 "$BIN" "$TMP/sjit_map_both.bx" >"$TMP/smb_on.out" 2>"$TMP/smb_on.err"; smb_rc=$?
BLINE="$(grep '^sjit:' "$TMP/smb_on.err" | tail -1)"
if [ "$smb_rc" -eq 0 ] && echo "$BLINE" | grep -q "entries=1 native=1 deopt=0 errors=0 declined=0 compiled=1"; then
    ok "SJIT map+list function runs natively ($BLINE)"
else
    bad "SJIT map+list stats" "rc=$smb_rc $BLINE"
fi
BLOOMX_SJIT=1 "$BIN" --debug "$TMP/sjit_map_both.bx" >"$TMP/smb_dbg.txt" 2>&1
if grep -q "func:strings+lists+maps" "$TMP/smb_dbg.txt"; then
    ok "SJIT --debug labels a map+list site func:strings+lists+maps"
else
    bad "SJIT --debug map+list label" "$(grep SJIT "$TMP/smb_dbg.txt" | head -2)"
fi
cat > "$TMP/sjit_map_err.bx" <<'BX'
func bad(tag, i) -> str: [
    letx m: #{"a": 1, "b": 2}
    <~ m[i]
]
write(bad("t", 1))
write(bad("t", 7))
BX
"$BIN" "$TMP/sjit_map_err.bx" >"$TMP/sme_plain.out" 2>"$TMP/sme_plain.err"; sme_prc=$?
BLOOMX_SJIT=1 BLOOMX_SJIT_STATS=1 "$BIN" "$TMP/sjit_map_err.bx" >"$TMP/sme_on.out" 2>"$TMP/sme_on.err"; sme_orc=$?
sed '/^sjit: /d' "$TMP/sme_on.err" > "$TMP/sme_on.err2"
if [ "$sme_prc" -eq "$sme_orc" ] && [ "$sme_prc" -ne 0 ] \
   && cmp -s "$TMP/sme_plain.out" "$TMP/sme_on.out" \
   && cmp -s "$TMP/sme_plain.err" "$TMP/sme_on.err2"; then
    ok "SJIT map uncaught error parity (rc=$sme_orc)"
else
    bad "SJIT map uncaught error parity" "plain=$sme_prc on=$sme_orc"
fi

cat > "$TMP/sjit_call.bx" <<'BX'
func shout(s) -> str: [
    letx t: str.upper(s)
    <~ t + "!"
]
func wrap(s) -> str: [ <~ shout(s) + "?" ]
write(wrap("hi"))
write(wrap("yo"))
BX
"$BIN" "$TMP/sjit_call.bx" >"$TMP/sc_plain.out" 2>"$TMP/sc_plain.err"; sc_prc=$?
BLOOMX_SJIT=1 BLOOMX_SJIT_STATS=1 "$BIN" "$TMP/sjit_call.bx" >"$TMP/sc_on.out" 2>"$TMP/sc_on.err"; sc_orc=$?
sed '/^sjit: /d' "$TMP/sc_on.err" > "$TMP/sc_on.err2"
CLINE="$(grep '^sjit:' "$TMP/sc_on.err" | tail -1)"
if [ "$sc_prc" -eq 0 ] && [ "$sc_orc" -eq 0 ] \
   && cmp -s "$TMP/sc_plain.out" "$TMP/sc_on.out" \
   && cmp -s "$TMP/sc_plain.err" "$TMP/sc_on.err2" \
   && echo "$CLINE" | grep -q "entries=2 native=2 deopt=0 errors=0 declined=0 compiled=1"; then
    ok "SJIT inline-call parity and stats ($CLINE)"
else
    bad "SJIT inline-call parity/stats" "plain=$sc_prc on=$sc_orc $CLINE"
fi
BLOOMX_SJIT=1 "$BIN" --debug "$TMP/sjit_call.bx" >"$TMP/sc_dbg.txt" 2>&1
if grep -q "func:strings" "$TMP/sc_dbg.txt"; then
    ok "SJIT --debug labels an inline-call site func:strings"
else
    bad "SJIT --debug inline-call label" "$(grep SJIT "$TMP/sc_dbg.txt" | head -2)"
fi
cat > "$TMP/sjit_call_rebind.bx" <<'BX'
func up(s) -> str: [ <~ str.upper(s) ]
func down(s) -> str: [ <~ str.lower(s) ]
func use_up(s) -> str: [ <~ up(s) + "!" ]
write(use_up("ab"))
up = down
write(use_up("AB"))
BX
"$BIN" "$TMP/sjit_call_rebind.bx" >"$TMP/scr_plain.out" 2>"$TMP/scr_plain.err"; scr_prc=$?
BLOOMX_SJIT=1 BLOOMX_SJIT_STATS=1 "$BIN" "$TMP/sjit_call_rebind.bx" >"$TMP/scr_on.out" 2>"$TMP/scr_on.err"; scr_orc=$?
sed '/^sjit: /d' "$TMP/scr_on.err" > "$TMP/scr_on.err2"
RLINE="$(grep '^sjit:' "$TMP/scr_on.err" | tail -1)"
if [ "$scr_prc" -eq 0 ] && [ "$scr_orc" -eq 0 ] \
   && cmp -s "$TMP/scr_plain.out" "$TMP/scr_on.out" \
   && cmp -s "$TMP/scr_plain.err" "$TMP/scr_on.err2" \
   && echo "$RLINE" | grep -q "entries=3 native=2 deopt=1 errors=0 declined=0 compiled=2"; then
    ok "SJIT callee rebind deopts to VM with live binding ($RLINE)"
else
    bad "SJIT callee rebind deopt" "plain=$scr_prc on=$scr_orc $RLINE"
fi
cat > "$TMP/sjit_call_err.bx" <<'BX'
func pop_twice(xs) -> int: [
    letx a: list.pop(xs)
    letx b: list.pop(xs)
    <~ len(xs)
]
func caller(s) -> int: [
    <~ pop_twice(str.split(s, ","))
]
write(str.from(caller("a,b")))
write(str.from(caller("a")))
BX
"$BIN" "$TMP/sjit_call_err.bx" >"$TMP/sce_plain.out" 2>"$TMP/sce_plain.err"; sce_prc=$?
BLOOMX_SJIT=1 BLOOMX_SJIT_STATS=1 "$BIN" "$TMP/sjit_call_err.bx" >"$TMP/sce_on.out" 2>"$TMP/sce_on.err"; sce_orc=$?
sed '/^sjit: /d' "$TMP/sce_on.err" > "$TMP/sce_on.err2"
if [ "$sce_prc" -eq "$sce_orc" ] && [ "$sce_prc" -ne 0 ] \
   && cmp -s "$TMP/sce_plain.out" "$TMP/sce_on.out" \
   && cmp -s "$TMP/sce_plain.err" "$TMP/sce_on.err2" \
   && grep -q "list.pop() called on empty list" "$TMP/sce_on.err2"; then
    ok "SJIT uncaught callee error parity incl. line:col (rc=$sce_orc)"
else
    bad "SJIT uncaught callee error parity" "plain=$sce_prc on=$sce_orc"
fi

# Stage 5b: function-valued parameter inline cache (two helper identities).
cat > "$TMP/sjit_call_param.bx" <<'BX'
func shout(s) -> str: [ <~ str.upper(s) + "!" ]
func calm(s) -> str: [ <~ str.lower(s) + "." ]
func apply(f, s) -> str: [ <~ f(s) + "?" ]
write(apply(shout, "hi"))
write(apply(calm, "HI"))
write(apply(shout, "yo"))
write(apply(calm, "YO"))
BX
"$BIN" "$TMP/sjit_call_param.bx" >"$TMP/scp_plain.out" 2>"$TMP/scp_plain.err"; scp_prc=$?
BLOOMX_SJIT=1 BLOOMX_SJIT_STATS=1 "$BIN" "$TMP/sjit_call_param.bx" >"$TMP/scp_on.out" 2>"$TMP/scp_on.err"; scp_orc=$?
sed '/^sjit: /d' "$TMP/scp_on.err" > "$TMP/scp_on.err2"
PLINE="$(grep '^sjit:' "$TMP/scp_on.err" | tail -1)"
if [ "$scp_prc" -eq 0 ] && [ "$scp_orc" -eq 0 ] \
   && cmp -s "$TMP/scp_plain.out" "$TMP/scp_on.out" \
   && cmp -s "$TMP/scp_plain.err" "$TMP/scp_on.err2" \
   && echo "$PLINE" | grep -q "entries=4 native=4 deopt=0 errors=0 declined=0 compiled=2"; then
    ok "SJIT function-valued param inline cache: two helpers, two specs ($PLINE)"
else
    bad "SJIT function-valued param inline cache" "plain=$scp_prc on=$scp_orc $PLINE"
fi

# Stage 5b: letx local function alias; rebound env binding deopts.
cat > "$TMP/sjit_call_alias.bx" <<'BX'
func shout(s) -> str: [ <~ str.upper(s) + "!" ]
func calm(s) -> str: [ <~ str.lower(s) + "." ]
func work(s) -> str: [
    letx f: shout
    <~ f(s)
]
write(work("HI"))
shout = calm
write(work("HI"))
write(work("Yo"))
BX
"$BIN" "$TMP/sjit_call_alias.bx" >"$TMP/sca_plain.out" 2>"$TMP/sca_plain.err"; sca_prc=$?
BLOOMX_SJIT=1 BLOOMX_SJIT_STATS=1 "$BIN" "$TMP/sjit_call_alias.bx" >"$TMP/sca_on.out" 2>"$TMP/sca_on.err"; sca_orc=$?
sed '/^sjit: /d' "$TMP/sca_on.err" > "$TMP/sca_on.err2"
ALINE="$(grep '^sjit:' "$TMP/sca_on.err" | tail -1)"
if [ "$sca_prc" -eq 0 ] && [ "$sca_orc" -eq 0 ] \
   && cmp -s "$TMP/sca_plain.out" "$TMP/sca_on.out" \
   && cmp -s "$TMP/sca_plain.err" "$TMP/sca_on.err2" \
   && echo "$ALINE" | grep -q "entries=5 native=3 deopt=2 errors=0 declined=0 compiled=2"; then
    ok "SJIT letx function alias + rebound binding deopts ($ALINE)"
else
    bad "SJIT letx function alias/rebind" "plain=$sca_prc on=$sca_orc $ALINE"
fi


# Stage 5c: closure capturing a factory parameter, inlined through a
# function-valued parameter (capture validated and snapshotted per entry).
cat > "$TMP/sjit_cap_closure.bx" <<'BX'
func make_adder(k) -> func: [
    <~ func(x) -> str: [ <~ str.from(k) + ":" + x ]
]
func apply(f, s) -> str: [ <~ f(s) ]
letx add3: make_adder(3)
write(apply(add3, "hi"))
BX
"$BIN" "$TMP/sjit_cap_closure.bx" >"$TMP/scc_plain.out" 2>"$TMP/scc_plain.err"; scc_prc=$?
BLOOMX_SJIT=1 BLOOMX_SJIT_STATS=1 "$BIN" "$TMP/sjit_cap_closure.bx" >"$TMP/scc_on.out" 2>"$TMP/scc_on.err"; scc_orc=$?
sed '/^sjit: /d' "$TMP/scc_on.err" > "$TMP/scc_on.err2"
CLINE="$(grep '^sjit:' "$TMP/scc_on.err" | tail -1)"
if [ "$scc_prc" -eq 0 ] && [ "$scc_orc" -eq 0 ] \
   && cmp -s "$TMP/scc_plain.out" "$TMP/scc_on.out" \
   && cmp -s "$TMP/scc_plain.err" "$TMP/scc_on.err2" \
   && echo "$CLINE" | grep -q "entries=1 native=1 deopt=0 errors=0 declined=0 compiled=1"; then
    ok "SJIT closure capture through func parameter runs native ($CLINE)"
else
    bad "SJIT closure capture through func parameter" "plain=$scc_prc on=$scc_orc $CLINE"
fi

# Stage 5c: captured write-back (outer binding updated) and a rebound closure
# identity deopting the alias caller to the VM.
cat > "$TMP/sjit_cap_write.bx" <<'BX'
letx c: 0
func setc(v) -> int: [
    c = v
    <~ c
]
write(setc(4))
write(c)
func make_adder(k) -> func: [
    <~ func(x) -> str: [ <~ str.from(k) + ":" + x ]
]
letx addx: make_adder(1)
func run(s) -> str: [
    letx g: addx
    <~ g(s)
]
write(run("a"))
addx = make_adder(2)
write(run("a"))
BX
"$BIN" "$TMP/sjit_cap_write.bx" >"$TMP/scw_plain.out" 2>"$TMP/scw_plain.err"; scw_prc=$?
BLOOMX_SJIT=1 BLOOMX_SJIT_STATS=1 "$BIN" "$TMP/sjit_cap_write.bx" >"$TMP/scw_on.out" 2>"$TMP/scw_on.err"; scw_orc=$?
sed '/^sjit: /d' "$TMP/scw_on.err" > "$TMP/scw_on.err2"
WLINE="$(grep '^sjit:' "$TMP/scw_on.err" | tail -1)"
if [ "$scw_prc" -eq 0 ] && [ "$scw_orc" -eq 0 ] \
   && cmp -s "$TMP/scw_plain.out" "$TMP/scw_on.out" \
   && cmp -s "$TMP/scw_plain.err" "$TMP/scw_on.err2" \
   && echo "$WLINE" | grep -q "entries=4 native=3 deopt=1 errors=0 declined=0 compiled=3"; then
    ok "SJIT captured write-back + rebound closure deopt ($WLINE)"
else
    bad "SJIT captured write-back + rebound closure deopt" "plain=$scw_prc on=$scw_orc $WLINE"
fi


# Stage 6a: compile-time ownership.  The compiler asks JIT's read-only shape
# check once at function compile.  If JIT can never take the body, the chunk
# is stamped func_jit_declined: calls skip the per-call JIT probe and go to
# a SJIT site when one exists, else straight to the VM.  JIT-takeable bodies
# keep today's order (JIT first, SJIT as fallback).  With BLOOMX_SJIT=0
# nothing is stamped and the JIT counters are unchanged.
cat > "$TMP/sjit_owner.bx" <<'BX'
func add(a, b) -> int: [
    <~ a + b
]
func greet(s) -> str: [
    <~ "hi " + s
]
func work(s) -> str: [
    letx i: 0
    letx acc: ""
    cycle while i <| 2: [
        acc = acc + s
        i = i + 1
    ]
    <~ acc
]
func make_adder(k) -> func: [
    <~ func(x) -> str: [ <~ str.from(k) + ":" + x ]
]
letx add9: make_adder(9)
func runcap(s) -> str: [
    letx f: add9
    <~ f(s)
]
write(add(2, 3))
write(greet("a"))
write(work("b"))
write(runcap("c"))
BX
"$BIN" "$TMP/sjit_owner.bx" >"$TMP/so_off.out" 2>"$TMP/so_off.err"; so_off_rc=$?
BLOOMX_SJIT=0 BLOOMX_JIT_FUNC_STATS=1 "$BIN" "$TMP/sjit_owner.bx" >"$TMP/so_jitonly.out" 2>"$TMP/so_jitonly.err"; so_jrc=$?
BLOOMX_SJIT=1 BLOOMX_SJIT_STATS=1 BLOOMX_JIT_FUNC_STATS=1 "$BIN" "$TMP/sjit_owner.bx" >"$TMP/so_on.out" 2>"$TMP/so_on.err"; so_on_rc=$?
sed -e '/^sjit: /d' -e '/^func-jit: /d' "$TMP/so_on.err" > "$TMP/so_on.err2"
SLINE="$(grep '^sjit:' "$TMP/so_on.err" | tail -1)"
JLINE_ON="$(grep '^func-jit:' "$TMP/so_on.err" | tail -1)"
JLINE_OFF="$(grep '^func-jit:' "$TMP/so_jitonly.err" | tail -1)"
BLOOMX_SJIT=1 "$BIN" --debug "$TMP/sjit_owner.bx" >"$TMP/so_dbg.txt" 2>&1
if [ "$so_off_rc" -eq 0 ] && [ "$so_jrc" -eq 0 ] && [ "$so_on_rc" -eq 0 ] \
   && cmp -s "$TMP/so_off.out" "$TMP/so_on.out" \
   && cmp -s "$TMP/so_off.out" "$TMP/so_jitonly.out" \
   && cmp -s "$TMP/so_off.err" "$TMP/so_on.err2" \
   && echo "$SLINE" | grep -q "sjit: entries=1 native=1 deopt=0 errors=0 declined=0 compiled=1" \
   && echo "$JLINE_ON" | grep -q "func-jit: entries=3 native=3 errors=0 fallback=0 compiled=3" \
   && echo "$JLINE_OFF" | grep -q "func-jit: entries=6 native=3 errors=0 fallback=3 compiled=3" \
   && grep -q "SJIT_FUNC .*func:strings owner=jit" "$TMP/so_dbg.txt" \
   && grep -q "SJIT_FUNC .*func:strings owner=sjit" "$TMP/so_dbg.txt"; then
    ok "SJIT Stage 6a ownership: JIT-declined bodies skip the JIT probe; JIT-takeable stays JIT ($SLINE / $JLINE_ON)"
else
    bad "SJIT Stage 6a ownership" "rc off=$so_off_rc jitonly=$so_jrc on=$so_on_rc sjit=[$SLINE] jit_on=[$JLINE_ON] jit_off=[$JLINE_OFF]"
fi

# Stage 6a: a body neither engine can compile (a cycle each over a mixed-type
# list: JIT-takeable shape that falls back at run time, no SJIT site) must
# skip the JIT probe when SJIT is on: no func-jit entry at all, SJIT declines
# it.  With SJIT off the JIT probe/counters are intact (one run-time fallback).
cat > "$TMP/sjit_owner_vm.bx" <<'BX'
func work() -> int: [
    letx xs: /[1, "x", 2]
    letx t: 0
    cycle each v in xs: [
        t = t + 1
    ]
    <~ t
]
write(work())
BX
"$BIN" "$TMP/sjit_owner_vm.bx" >"$TMP/sov_off.out" 2>"$TMP/sov_off.err"; sov_off_rc=$?
BLOOMX_SJIT=0 BLOOMX_JIT_FUNC_STATS=1 "$BIN" "$TMP/sjit_owner_vm.bx" >"$TMP/sov_jitonly.out" 2>"$TMP/sov_jitonly.err"; sov_jrc=$?
BLOOMX_SJIT=1 BLOOMX_SJIT_STATS=1 BLOOMX_JIT_FUNC_STATS=1 "$BIN" "$TMP/sjit_owner_vm.bx" >"$TMP/sov_on.out" 2>"$TMP/sov_on.err"; sov_on_rc=$?
sed -e '/^sjit: /d' -e '/^func-jit: /d' "$TMP/sov_on.err" > "$TMP/sov_on.err2"
VJ_ON="$(grep '^func-jit:' "$TMP/sov_on.err" | tail -1)"
VJ_OFF="$(grep '^func-jit:' "$TMP/sov_jitonly.err" | tail -1)"
if [ "$sov_off_rc" -eq 0 ] && [ "$sov_jrc" -eq 0 ] && [ "$sov_on_rc" -eq 0 ] \
   && cmp -s "$TMP/sov_off.out" "$TMP/sov_on.out" \
   && cmp -s "$TMP/sov_off.err" "$TMP/sov_on.err2" \
   && echo "$VJ_ON" | grep -q "func-jit: entries=0 native=0 errors=0 fallback=0 compiled=0" \
   && echo "$VJ_OFF" | grep -q "func-jit: entries=1 native=0 errors=0 fallback=1 compiled=0"; then
    ok "SJIT Stage 6a ownership: VM-only body skips JIT probe when SJIT is on (on: $VJ_ON; off: $VJ_OFF)"
else
    bad "SJIT Stage 6a VM-only body" "rc off=$sov_off_rc jitonly=$sov_jrc on=$sov_on_rc on=[$VJ_ON] off=[$VJ_OFF]"
fi

# Polish 2: JIT-owned and/or short-circuit (loop condition, deciding values,
# RHS division skipped, top-level block).  3-way stdout/stderr/rc parity.
cat > "$TMP/sjit_logic_jit.bx" <<'BX'
letx i: 0
letx sum: 0
letx df: 0.0
cycle while i <| 10 and i >= 0: [
    letx a: 0 and 7
    letx b: 5 and 7
    letx c: (i == 1) and ((10 / i) |> 0)
    df = 0.0 or 2.5
    sum = sum + a + b + i
    if c: [ sum = sum + 100 ]
    i = i + 1
]
write(sum)
write(df)
letx x: 5
letx y: 0
if x == 5 and x |> 0: [ y = y + 1 ]
if x == 4 or x == 5: [ y = y + 10 ]
write(y)
BX
if [ -x "$BIN" ] && [ -x /tmp/bx_sjit_vmonly ]; then
    /tmp/bx_sjit_vmonly "$TMP/sjit_logic_jit.bx" >"$TMP/lg_vm.out" 2>"$TMP/lg_vm.err"; lg_vm=$?
    BLOOMX_SJIT=0 BLOOMX_JIT_LOOP_STATS=1 BLOOMX_JIT_BLOCK_STATS=1 "$BIN" "$TMP/sjit_logic_jit.bx" >"$TMP/lg_jit.out" 2>"$TMP/lg_jit.err"; lg_jit=$?
    BLOOMX_SJIT=1 BLOOMX_SJIT_STATS=1 BLOOMX_JIT_LOOP_STATS=1 BLOOMX_JIT_BLOCK_STATS=1 "$BIN" "$TMP/sjit_logic_jit.bx" >"$TMP/lg_sj.out" 2>"$TMP/lg_sj.err"; lg_sj=$?
    sed -e '/^sjit: /d' -e '/^loop-jit: /d' -e '/^block-jit: /d' "$TMP/lg_sj.err" > "$TMP/lg_sj.err2"
    sed -e '/^loop-jit: /d' -e '/^block-jit: /d' "$TMP/lg_jit.err" > "$TMP/lg_jit.err2"
    LLINE="$(grep '^loop-jit:' "$TMP/lg_jit.err" | tail -1)"
    BLINE="$(grep '^block-jit:' "$TMP/lg_jit.err" | tail -1)"
    if [ "$lg_vm" -eq 0 ] && [ "$lg_jit" -eq 0 ] && [ "$lg_sj" -eq 0 ] \
       && cmp -s "$TMP/lg_vm.out" "$TMP/lg_jit.out" && cmp -s "$TMP/lg_vm.out" "$TMP/lg_sj.out" \
       && cmp -s "$TMP/lg_vm.err" "$TMP/lg_jit.err2" && cmp -s "$TMP/lg_vm.err" "$TMP/lg_sj.err2" \
       && echo "$LLINE" | grep -q "entries=1 native=1 errors=0 fallback=0 compiled=1" \
       && echo "$BLINE" | grep -q "entries=2 native=2 errors=0 fallback=0 compiled=2"; then
        ok "Polish 2: JIT loop/block and-or short-circuit native, 3-way parity ($LLINE)"
    else
        bad "Polish 2: JIT loop/block and-or" "rc vm=$lg_vm jit=$lg_jit sj=$lg_sj loop=[$LLINE] block=[$BLINE]"
    fi
else
    ok "Polish 2: JIT and-or CLI check skipped (needs ./bloomx with existing /tmp/bx_sjit_vmonly)"
fi

# JIT str() conversion compared with an erroring expression: the generated
# call to bx_jit_num_to_str must keep the frame base (rdi), the env slots
# (rsi) and a 16-byte-aligned stack, and the runtime error text must match
# the VM (regression: this used to segfault in optimized builds).
cat > "$TMP/jit_str_err.bx" <<'BX'
letx m: -9223372036854775807 - 1
letx c: 1.0
try: [ write(str(1) != ((2.0 * c) % -(m))) ] catch e: [ write("caught", e) ]
letx a: 5
try: [ write(str(a) != (1.0e308 % a)) ] catch e: [ write("caught", e) ]
write("after")
BX
jse_ok=1
for jse_mode in 0 1; do
    BLOOMX_SJIT=$jse_mode "$BIN" "$TMP/jit_str_err.bx" >"$TMP/jse.out" 2>"$TMP/jse.err"
    jse_rc=$?
    printf "caught integer overflow in unary '-'\ncaught '%%' requires integers\nafter\n" >"$TMP/jse.want"
    if [ "$jse_rc" -ne 0 ] || ! cmp -s "$TMP/jse.out" "$TMP/jse.want"; then jse_ok=0; fi
done
if [ "$jse_ok" -eq 1 ]; then
    ok "JIT str() temporary compared with an error: no crash, VM error text (SJIT 0/1)"
else
    bad "JIT str() temporary compared with an error" "rc=$jse_rc out=$(cat "$TMP/jse.out")"
fi

# Flat binary-operator chain: the compiler recurses on the AST spine
# (~22 KB per level), so the depth guard must stop before an 8 MB stack
# overflows.  A 400-term chain is rejected cleanly; a 200-term chain runs.
gen_chain() {
    local n="$1" out="$2" i=0
    {
        printf 'write('
        while [ "$i" -lt "$n" ]; do
            [ "$i" -gt 0 ] && printf '+'
            printf '1'
            i=$((i + 1))
        done
        printf ')\n'
    } > "$out"
}
gen_chain 400 "$TMP/deep_chain.bx"
"$BIN" "$TMP/deep_chain.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 1 ] && grep -q "expression or block nesting too deep: max 256" "$TMP/err" && ! grep -q "Segmentation" "$TMP/err"; then
    ok "deep flat 400-term chain: clean E200, no stack overflow"
else
    bad "deep flat 400-term chain" "rc=$rc stderr: $(head -5 "$TMP/err")"
fi
gen_chain 200 "$TMP/chain_ok.bx"
"$BIN" "$TMP/chain_ok.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && [ "$(cat "$TMP/out")" = "200" ]; then
    ok "flat 200-term chain still compiles and runs"
else
    bad "flat 200-term chain" "rc=$rc out=$(cat "$TMP/out") stderr: $(head -5 "$TMP/err")"
fi

# ── ord()/chr() round-trip sweep (VM and SJIT) ──────────────────────────────
# Sampled every valid code point class plus dense boundaries around the
# surrogate range, the BMP edge and U+10FFFF; invalid code points must be none.
cat > "$TMP/ord_chr.bx" <<'BX'
resonate "stdlib/str.bx"
letx bad: 0
letx tested: 0
letx cp: 1
cycle while cp <| 1114112: [
    if not (cp >= 55296 and cp <= 57343): [
        letx c: chr(cp)
        if type(c) == "str" and ord(c) == cp: [ tested = tested + 1 ] else: [
            bad = bad + 1
            if bad <| 5: [ write("MISMATCH cp=", cp) ]
        ]
    ]
    letx step: 7
    if cp >= 55290: [ step = 1 ]
    if cp >= 65540: [ step = 997 ]
    if cp >= 1112000: [ step = 1 ]
    cp = cp + step
]
letx ok_pts: /[1, 127, 128, 55295, 57344, 65534, 65535, 65536, 65537, 1112063, 1112064, 1114110, 1114111]
cycle each d in ok_pts: [
    letx c2: chr(d)
    if type(c2) == "str" and ord(c2) == d: [ tested = tested + 1 ] else: [
        write("DENSE_MISMATCH d=", d) bad = bad + 1
    ]
]
letx none_pts: /[0, -1, 55296, 57343, 1114112]
cycle each d in none_pts: [
    letx c3: chr(d)
    if type(c3) != "none": [ write("EXPECTED_NONE d=", d, " got=", type(c3)) bad = bad + 1 ]
]
write("tested=", tested, " bad=", bad)
BX
ord_ok=1
for ord_mode in 0 1; do
    BLOOMX_SJIT=$ord_mode "$BIN" "$TMP/ord_chr.bx" >"$TMP/ord.out" 2>"$TMP/ord.err"
    if [ $? -ne 0 ] || [ "$(cat "$TMP/ord.out")" != "tested= 18882  bad= 0" ]; then ord_ok=0; fi
done
if [ "$ord_ok" -eq 1 ]; then
    ok "ord()/chr() round-trip over sampled Unicode + boundaries (VM and SJIT)"
else
    bad "ord()/chr() round-trip" "out=$(head -4 "$TMP/ord.out") err=$(head -3 "$TMP/ord.err")"
fi

# ── --status / --json: constellation state file and optional neighbours ─────
ST="$TMP/status_home"
mkdir -p "$ST"
if HOME="$ST" XDG_STATE_HOME= BLOOMX_STATE_DIR= "$BIN" --status >"$TMP/st.out" 2>"$TMP/st.err"; then
    stf="$ST/.local/state/bloomx/status.json"
    if [ -f "$stf" ] && grep -q '"schema": 1' "$stf" && grep -q '"project": "bloomx"' "$stf" \
        && grep -q '"version": "' "$stf" && grep -q '"status": "ok"' "$stf" \
        && grep -q "state: $stf (written)" "$TMP/st.out" \
        && grep -q "neighbours: none publishing status" "$TMP/st.out" \
        && [ -z "$(find "$ST/.local/state/bloomx" -name '*.tmp.*')" ]; then
        ok "--status writes ~/.local/state/bloomx/status.json atomically and reports no neighbours"
    else
        bad "--status state file" "out: $(cat "$TMP/st.out") err: $(cat "$TMP/st.err")"
    fi
else
    bad "--status exits 0" "rc=$? err: $(cat "$TMP/st.err")"
fi

HOME="$ST" XDG_STATE_HOME= BLOOMX_STATE_DIR= "$BIN" --status --json >"$TMP/stj.out" 2>"$TMP/stj.err"
if [ $? -eq 0 ] && [ "$(wc -l < "$TMP/stj.out")" -eq 1 ] \
    && grep -Eq '^\{"schema":1,"project":"bloomx","version":"[^"]+","status":"ok","platform":"[a-z]+","pid":[0-9]+,"updated":[0-9]+,"published":true,"state_file":"[^"]+","neighbors":\[\]\}$' "$TMP/stj.out"; then
    ok "--status --json prints one machine-readable JSON line"
else
    bad "--status --json" "out: $(cat "$TMP/stj.out") err: $(cat "$TMP/stj.err")"
fi

# A neighbour that publishes status.json next to BloomX's state dir is listed.
mkdir -p "$ST/.local/state/bloomx-zoo"
printf '{"schema":1,"project":"bloomx-zoo","version":"2.0.0","status":"ok"}\n' > "$ST/.local/state/bloomx-zoo/status.json"
HOME="$ST" XDG_STATE_HOME= BLOOMX_STATE_DIR= "$BIN" --status --json >"$TMP/stj.out" 2>"$TMP/stj.err"
if grep -q '"neighbors":\[{"project":"bloomx-zoo","version":"2.0.0","status":"ok"}\]}$' "$TMP/stj.out"; then
    ok "--status lists an optional neighbour (bloomx-zoo) status file"
else
    bad "--status neighbour" "out: $(cat "$TMP/stj.out")"
fi

# XDG_STATE_HOME and BLOOMX_STATE_DIR override the location.
HOME="$ST" XDG_STATE_HOME="$TMP/xdg" BLOOMX_STATE_DIR= "$BIN" --status >"$TMP/st.out" 2>"$TMP/st.err"
if [ -f "$TMP/xdg/bloomx/status.json" ] && grep -q "state: $TMP/xdg/bloomx/status.json (written)" "$TMP/st.out"; then
    ok "--status honours XDG_STATE_HOME"
else
    bad "--status XDG_STATE_HOME" "out: $(cat "$TMP/st.out")"
fi
HOME="$ST" XDG_STATE_HOME="$TMP/xdg" BLOOMX_STATE_DIR="$TMP/custom/st" "$BIN" --status >"$TMP/st.out" 2>"$TMP/st.err"
if [ -f "$TMP/custom/st/status.json" ] && grep -q "state: $TMP/custom/st/status.json (written)" "$TMP/st.out"; then
    ok "--status honours BLOOMX_STATE_DIR"
else
    bad "--status BLOOMX_STATE_DIR" "out: $(cat "$TMP/st.out")"
fi

# A custom state dir not named "bloomx" must not list BloomX itself as a
# neighbour, while a real sibling neighbour is still discovered.
mkdir -p "$TMP/custom2/zoo"
printf '{"schema":1,"project":"bloomx-zoo","version":"2.0.0","status":"ok"}\n' > "$TMP/custom2/zoo/status.json"
BLOOMX_STATE_DIR="$TMP/custom2/st" "$BIN" --status --json >"$TMP/stj.out" 2>"$TMP/stj.err"
if grep -q '"neighbors":\[{"project":"bloomx-zoo","version":"2.0.0","status":"ok"}\]}$' "$TMP/stj.out"; then
    ok "--status does not self-list a custom-named state dir (real neighbour still shown)"
else
    bad "--status custom state dir self-listing" "out: $(cat "$TMP/stj.out") err: $(cat "$TMP/stj.err")"
fi

# Degrades gracefully: no state location, or an unwritable one.
if env -u HOME -u XDG_STATE_HOME -u BLOOMX_STATE_DIR "$BIN" --status >"$TMP/st.out" 2>"$TMP/st.err"; then
    if grep -q "state: not written" "$TMP/st.out"; then
        ok "--status without HOME still reports and exits 0"
    else
        bad "--status without HOME" "out: $(cat "$TMP/st.out")"
    fi
else
    bad "--status without HOME exits 0" "rc=$? err: $(cat "$TMP/st.err")"
fi
if BLOOMX_STATE_DIR=/dev/null/nope "$BIN" --status >"$TMP/st.out" 2>"$TMP/st.err"; then
    if grep -q "(not written)" "$TMP/st.out" && grep -q "could not write" "$TMP/st.err"; then
        ok "--status with an unwritable state dir warns on stderr and still exits 0"
    else
        bad "--status unwritable dir" "out: $(cat "$TMP/st.out") err: $(cat "$TMP/st.err")"
    fi
else
    bad "--status unwritable dir exits 0" "rc=$? err: $(cat "$TMP/st.err")"
fi

"$BIN" --json >"$TMP/st.out" 2>"$TMP/st.err"; jrc=$?
if [ $jrc -eq 1 ] && grep -q -- "--json only applies to --status" "$TMP/st.err" && [ ! -s "$TMP/st.out" ]; then
    ok "--json without --status is rejected cleanly"
else
    bad "--json without --status" "rc=$jrc err: $(cat "$TMP/st.err")"
fi
"$BIN" --status x.bx >"$TMP/st.out" 2>"$TMP/st.err"; src=$?
if [ $src -eq 1 ] && grep -q -- "--status does not take a script" "$TMP/st.err" && [ ! -s "$TMP/st.out" ]; then
    ok "--status with a script argument is rejected cleanly"
else
    bad "--status with a script" "rc=$src err: $(cat "$TMP/st.err")"
fi

# S6 / former item G: a loop in a function with NO handle-typed binding must
# run natively. Two paths: the function-body JIT compiles the whole body, or
# (when the body declines) the loop JIT compiles the loop by itself.
cat > "$TMP/g_func_loop.bx" <<'BX'
func f(n: int) -> int: [
    letx acc: 0
    letx i: 0
    cycle while i <| n: [
        acc = (acc + i) % 1000000007
        i = i + 1
    ]
    <~ acc
]
write(f(1000))
BX
BLOOMX_JIT_FUNC_STATS=1 BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/g_func_loop.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && grep -qx "499500" "$TMP/out" \
   && grep -q "func-jit: entries=1 native=1 errors=0 fallback=0 compiled=1" "$TMP/err"; then
    ok "S6: a loop in a function with no handle binding runs in the function-body JIT"
else
    bad "S6 function-body loop" "rc=$rc out: $(cat "$TMP/out" | tr '\n' '|') stderr: $(grep 'jit:' "$TMP/err" | tr '\n' '|')"
fi

cat > "$TMP/g_loop_only.bx" <<'BX'
func g(n: int) -> int: [
    letx m: #{"a": 1}
    letx acc: 0
    letx i: 0
    cycle while i <| n: [
        acc = (acc + i) % 1000000007
        i = i + 1
    ]
    <~ acc + m["a"] - 1
]
write(g(1000))
BX
BLOOMX_JIT_FUNC_STATS=1 BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/g_loop_only.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && grep -qx "499500" "$TMP/out" \
   && grep -q "loop-jit: entries=1 native=1 errors=0 fallback=0 compiled=1" "$TMP/err"; then
    ok "S6: when the function body declines, the loop JIT compiles its loop with no handle binding"
else
    bad "S6 loop-JIT fallback" "rc=$rc out: $(cat "$TMP/out" | tr '\n' '|') stderr: $(grep 'jit:' "$TMP/err" | tr '\n' '|')"
fi

# P3 S4: str.from(x) on int/float/bool compiles natively in loop and function
# sites and formats exactly like the VM (value_to_str).
# String concatenation is a function-body feature; loop sites test the
# str.from results by comparing them with string literals.
cat > "$TMP/s4_loop.bx" <<'BX'
letx t: 0
letx i: 0
cycle while i <| 4: [
    letx a: str.from(i - 2)
    letx b: str.from(i == 2)
    if a == "-1": [ t = t + 1 ]
    if a == "1": [ t = t + 10 ]
    if b == "true": [ t = t + 100 ]
    if b == "false": [ t = t + 1000 ]
    i = i + 1
]
write(t)
BX
BLOOMX_JIT_LOOP_STATS=1 "$BIN" "$TMP/s4_loop.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && grep -qx -- "3111" "$TMP/out" \
   && grep -q "loop-jit: entries=1 native=1 errors=0 fallback=0 compiled=1" "$TMP/err"; then
    ok "S4: str.from(int/bool) in a loop compiles natively"
else
    bad "S4 str.from loop" "rc=$rc out: $(cat "$TMP/out" | tr '\n' '|') stderr: $(grep 'jit:' "$TMP/err" | tr '\n' '|')"
fi

cat > "$TMP/s4_func.bx" <<'BX'
func g(n: int) -> str: [
    letx s: ""
    letx i: 0
    cycle while i <| n: [
        letx a: str.from(i - 2)
        letx b: str.from(i == 2)
        s = s + a
        s = s + b
        s = s + ";"
        i = i + 1
    ]
    <~ s
]
func h() -> str: [ <~ str.from(2.5) ]
write(g(4))
write(h())
BX
BLOOMX_JIT_FUNC_STATS=1 "$BIN" "$TMP/s4_func.bx" >"$TMP/out" 2>"$TMP/err"
rc=$?
if [ $rc -eq 0 ] && grep -qx -- "-2false;-1false;0true;1false;" "$TMP/out" \
   && grep -qx -- "2.5" "$TMP/out" \
   && grep -q "func-jit: entries=2 native=2 errors=0 fallback=0 compiled=2" "$TMP/err"; then
    ok "S4: str.from(int/bool/float) in function sites compiles natively"
else
    bad "S4 str.from function" "rc=$rc out: $(cat "$TMP/out" | tr '\n' '|') stderr: $(grep 'jit:' "$TMP/err" | tr '\n' '|')"
fi

printf "\n  Results: %d passed, %d failed\n" "$PASS" "$FAIL"
test "$FAIL" -eq 0
