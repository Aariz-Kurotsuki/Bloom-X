#!/bin/sh
# SJIT Stage 0 check: markers are emitted when BLOOMX_SJIT_MARK=1, the SJIT
# entry always declines (native=0), and out/err/exit are byte-identical to a
# VM-only build and to a normal run without markers.
set -u
BIN="${1:-./bloomx}"
VMONLY="${2:-/tmp/bx_sjit_vmonly}"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
FAIL=0

cat > "$TMP/prog.bx" <<'BX'
func greet(name) -> str: [
    letx out: ""
    letx i: 0
    cycle while i <| 3: [
        out = out + name
        i = i + 1
    ]
    <~ "Hello, " + out
]
write(greet("Al"))
letx s: "x"
cycle while s != "xxxxx": [
    s = s + "x"
]
write(s)
if s == "xxxxx": [ write("ok") ]
BX

"$BIN" "$TMP/prog.bx" >"$TMP/plain.out" 2>"$TMP/plain.err"; plain_rc=$?
"$VMONLY" "$TMP/prog.bx" >"$TMP/vm.out" 2>"$TMP/vm.err"; vm_rc=$?
BLOOMX_SJIT_MARK=1 BLOOMX_SJIT_STATS=1 "$BIN" "$TMP/prog.bx" >"$TMP/sjit.out" 2>"$TMP/sjit.err"; sjit_rc=$?

if [ $plain_rc -ne $vm_rc ] || [ $sjit_rc -ne $vm_rc ] \
   || ! cmp -s "$TMP/plain.out" "$TMP/vm.out" \
   || ! cmp -s "$TMP/sjit.out" "$TMP/vm.out"; then
    echo "FAIL: output differs (plain=$plain_rc sjit=$sjit_rc vm=$vm_rc)"; FAIL=1
else
    echo "PASS: outputs identical with/without markers and vs VM-only"
fi

if grep -q "^sjit: entries=3 native=0 deopt=0 errors=0 declined=3 compiled=0$" "$TMP/sjit.err"; then
    echo "PASS: stats line entries=3 native=0 declined=3"
else
    echo "FAIL: stats line: $(grep sjit: "$TMP/sjit.err")"; FAIL=1
fi

BLOOMX_SJIT_MARK=1 "$BIN" --debug "$TMP/prog.bx" >"$TMP/dbg.txt" 2>&1
n_sjit=$(grep -c " SJIT " "$TMP/dbg.txt")
n_func=$(grep -c " SJIT_FUNC " "$TMP/dbg.txt")
if [ "$n_sjit" -eq 2 ] && [ "$n_func" -eq 1 ]; then
    echo "PASS: --debug shows 2 SJIT + 1 SJIT_FUNC markers"
else
    echo "FAIL: --debug markers SJIT=$n_sjit SJIT_FUNC=$n_func"; FAIL=1
fi

# Default build emits no markers (bytecode unchanged).
"$BIN" --debug "$TMP/prog.bx" >"$TMP/dbg0.txt" 2>&1
if grep -q " SJIT" "$TMP/dbg0.txt"; then
    echo "FAIL: markers present without BLOOMX_SJIT_MARK"; FAIL=1
else
    echo "PASS: no markers by default"
fi

exit $FAIL
