#!/usr/bin/env bash
# bxaot test suite.
#
# Always runs: golden cases (native output vs expected .out), local
# (bxaot-specific semantics) cases, runtime-trap cases (exit 70 + exact
# stderr + expected stdout) and compile-error cases (exit 1, message, no
# output file).
#
# If a Bloom-X interpreter is available (BLOOMX=/path/to/bloomx or bloomx on
# PATH) and --no-diff was not passed, also runs differential tests against the
# VM: every golden case and trap, plus deterministically generated programs
# from gen_fuzz.py.  Set BXAOT_NO_DIFF=1 or pass --no-diff to skip.
set -u

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd) || exit 2
root=$(CDPATH= cd -- "$here/.." && pwd) || exit 2
BXAOT="${BXAOT:-$root/bxaot}"
no_diff=${BXAOT_NO_DIFF:-0}
for arg in "$@"; do
    case "$arg" in
        --no-diff) no_diff=1 ;;
        -h|--help) sed -n '2,14p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
        *) echo "usage: $0 [--no-diff]" >&2; exit 2 ;;
    esac
done
if [ ! -x "$BXAOT" ]; then
    echo "run_tests.sh: bxaot binary not found at $BXAOT (run make first)" >&2
    exit 2
fi
tmp=$(mktemp -d "${TMPDIR:-/tmp}/bxaot-tests.XXXXXX") || exit 2
trap 'rm -rf "$tmp"' EXIT

pass=0
fail=0
note_fail() {
    echo "FAIL $1: $2"
    fail=$((fail + 1))
}

# ── golden positive cases ────────────────────────────────────────────────
for bx in "$here"/cases/*.bx; do
    [ -e "$bx" ] || continue
    name=$(basename "$bx" .bx)
    bin="$tmp/case_$name"
    rm -f "$bin"
    if ! "$BXAOT" -o "$bin" "$bx" >"$tmp/c.out" 2>"$tmp/c.err"; then
        note_fail "$name" "compile failed: $(head -1 "$tmp/c.err")"
        continue
    fi
    set +e
    "$bin" >"$tmp/out" 2>"$tmp/err"
    rc=$?
    set -e
    if [ "$rc" -ne 0 ]; then
        note_fail "$name" "exit $rc: $(head -1 "$tmp/err")"
    elif ! cmp -s "$here/cases/$name.out" "$tmp/out"; then
        note_fail "$name" "stdout differs from cases/$name.out"
    else
        pass=$((pass + 1))
    fi
done

# ── bxaot-specific local semantics (not differential) ────────────────────
for bx in "$here"/local/*.bx; do
    [ -e "$bx" ] || continue
    name=$(basename "$bx" .bx)
    bin="$tmp/local_$name"
    rm -f "$bin"
    if ! "$BXAOT" -o "$bin" "$bx" >"$tmp/c.out" 2>"$tmp/c.err"; then
        note_fail "local/$name" "compile failed: $(head -1 "$tmp/c.err")"
        continue
    fi
    set +e
    "$bin" >"$tmp/out" 2>"$tmp/err"
    rc=$?
    set -e
    if [ "$rc" -ne 0 ]; then
        note_fail "local/$name" "exit $rc"
    elif ! cmp -s "$here/local/$name.out" "$tmp/out"; then
        note_fail "local/$name" "stdout differs from local/$name.out"
    else
        pass=$((pass + 1))
    fi
done

# ── runtime trap cases ──────────────────────────────────────────────────
for bx in "$here"/traps/*.bx; do
    [ -e "$bx" ] || continue
    name=$(basename "$bx" .bx)
    bin="$tmp/trap_$name"
    rm -f "$bin"
    if ! "$BXAOT" -o "$bin" "$bx" >"$tmp/c.out" 2>"$tmp/c.err"; then
        note_fail "trap/$name" "compile failed: $(head -1 "$tmp/c.err")"
        continue
    fi
    set +e
    "$bin" >"$tmp/out" 2>"$tmp/err"
    rc=$?
    set -e
    if [ "$rc" -ne 70 ]; then
        note_fail "trap/$name" "expected exit 70, got $rc"
    elif ! cmp -s "$here/traps/$name.err" "$tmp/err"; then
        note_fail "trap/$name" "stderr differs from traps/$name.err"
    elif [ -f "$here/traps/$name.out" ] && ! cmp -s "$here/traps/$name.out" "$tmp/out"; then
        note_fail "trap/$name" "stdout differs from traps/$name.out"
    else
        pass=$((pass + 1))
    fi
done

# ── compile-error cases ─────────────────────────────────────────────────
for bx in "$here"/cerr/*.bx; do
    [ -e "$bx" ] || continue
    name=$(basename "$bx" .bx)
    bin="$tmp/cerr_$name"
    rm -f "$bin"
    set +e
    msg=$("$BXAOT" -o "$bin" "$bx" 2>&1)
    rc=$?
    set -e
    want=$(cat "$here/cerr/$name.msg")
    if [ "$rc" -ne 1 ]; then
        note_fail "cerr/$name" "expected exit 1, got $rc"
    elif [ -e "$bin" ]; then
        note_fail "cerr/$name" "compiler created an output file despite the error"
    elif [[ "$msg" != *"$want"* ]]; then
        note_fail "cerr/$name" "stderr missing '$want': $msg"
    else
        pass=$((pass + 1))
    fi
done

# ── differential tests against the Bloom-X VM ───────────────────────────
vm="${BLOOMX:-}"
if [ -z "$vm" ]; then
    if command -v bloomx >/dev/null 2>&1; then vm=$(command -v bloomx); fi
fi
diff_ran=0
if [ "$no_diff" = 0 ] && [ -n "$vm" ] && [ -x "$vm" ]; then
    diff_ran=1
    for bx in "$here"/cases/*.bx; do
        [ -e "$bx" ] || continue
        name=$(basename "$bx" .bx)
        bin="$tmp/diff_$name"
        rm -f "$bin"
        if ! "$BXAOT" -o "$bin" "$bx" >"$tmp/c.out" 2>"$tmp/c.err"; then
            note_fail "diff/$name" "compile failed: $(head -1 "$tmp/c.err")"
            continue
        fi
        set +e
        "$bin" >"$tmp/a.out" 2>"$tmp/a.err"; arc=$?
        "$vm" --no-cache "$bx" >"$tmp/v.out" 2>"$tmp/v.err"; vrc=$?
        set -e
        if [ "$arc" -ne 0 ] || [ "$vrc" -ne 0 ]; then
            note_fail "diff/$name" "exit mismatch (aot $arc, vm $vrc)"
        elif ! cmp -s "$tmp/a.out" "$tmp/v.out"; then
            note_fail "diff/$name" "stdout differs from VM"
        else
            pass=$((pass + 1))
        fi
    done
    for bx in "$here"/traps/*.bx; do
        [ -e "$bx" ] || continue
        name=$(basename "$bx" .bx)
        bin="$tmp/dtrap_$name"
        rm -f "$bin"
        if ! "$BXAOT" -o "$bin" "$bx" >"$tmp/c.out" 2>"$tmp/c.err"; then
            note_fail "diff/trap/$name" "compile failed: $(head -1 "$tmp/c.err")"
            continue
        fi
        set +e
        "$bin" >"$tmp/a.out" 2>"$tmp/a.err"; arc=$?
        "$vm" --no-cache "$bx" >"$tmp/v.out" 2>"$tmp/v.err"; vrc=$?
        set -e
        if [ "$arc" -ne 70 ] || [ "$vrc" -eq 0 ]; then
            note_fail "diff/trap/$name" "expected aot 70 and vm nonzero, got aot $arc vm $vrc"
        elif ! cmp -s "$tmp/a.out" "$tmp/v.out"; then
            note_fail "diff/trap/$name" "stdout before trap differs from VM"
        else
            pass=$((pass + 1))
        fi
    done
    if command -v python3 >/dev/null 2>&1; then
        fuzz_out=$(python3 "$here/gen_fuzz.py" --bxaot "$BXAOT" --bloomx "$vm" \
                   --count "${BXAOT_FUZZ_COUNT:-20}" 2>&1)
        frc=$?
        echo "$fuzz_out" | tail -1
        if [ "$frc" -ne 0 ]; then
            echo "$fuzz_out" | grep -v '^fuzz:' | head -20
            fail=$((fail + frc))
        else
            pass=$((pass + 1))
        fi
    else
        echo "differential fuzz: skipped (python3 not found)"
    fi
else
    echo "differential tests: skipped (no bloomx interpreter found; set BLOOMX=path)"
fi

echo "bxaot tests: $pass passed, $fail failed (differential: $([ "$diff_ran" = 1 ] && echo yes || echo no))"
[ "$fail" -eq 0 ]
