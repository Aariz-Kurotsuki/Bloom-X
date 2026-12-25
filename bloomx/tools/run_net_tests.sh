#!/usr/bin/env bash
# tools/run_net_tests.sh — run the two-process networking tests.
#
# Each test file is both ends of the conversation: it is started twice with
#   bloomx <test>.bx server <port> <tmpdir>
#   bloomx <test>.bx client <port> <tmpdir>
# so the receiver actively processes frames while the sender is blocked in
# net.flush() waiting for TRANSFER_OK / FILE_END_OK.
#
# Usage: tools/run_net_tests.sh [test_name ...]   (default: all listed below)
set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BIN="${BLOOMX_BIN:-$ROOT/bloomx}"
TESTS=("$@")
if [ ${#TESTS[@]} -eq 0 ]; then
    TESTS=(test_net_handshake test_net_negotiate test_net_file test_net_stdlib test_net_package test_net_close_flush test_net_recv_file_pending)
fi

if [ ! -x "$BIN" ]; then
    echo "run_net_tests: interpreter not found at $BIN (run make first)" >&2
    exit 1
fi

listening() {
    if command -v ss >/dev/null 2>&1; then
        ss -Hltn "sport = :$1" 2>/dev/null | grep -q .
    else
        return 1
    fi
}

pick_port() {
    for try in 1 2 3 4 5 6 7 8; do
        p=$(( 20000 + (RANDOM % 30000) ))
        listening "$p" || { echo "$p"; return; }
    done
    echo $(( 20000 + (RANDOM % 30000) ))
}

PASS=0
FAIL=0
for name in "${TESTS[@]}"; do
    script="$ROOT/examples/03-stdlib/$name.bx"
    if [ ! -f "$script" ]; then
        echo "  FAIL  $name (missing $script)"
        FAIL=$((FAIL + 1))
        continue
    fi
    tmp="$(mktemp -d "${TMPDIR:-/tmp}/bx_nettest.XXXXXX")"
    port="$(pick_port)"
    "$BIN" "$script" server "$port" "$tmp" >"$tmp/server.out" 2>"$tmp/server.err" &
    spid=$!
    sleep 0.35
    ( cd "$ROOT" && timeout 40 "$BIN" "$script" client "$port" "$tmp" >"$tmp/client.out" 2>"$tmp/client.err" )
    cr=$?
    w=0
    while kill -0 "$spid" 2>/dev/null && [ "$w" -lt 450 ]; do sleep 0.1; w=$((w + 1)); done
    if kill -0 "$spid" 2>/dev/null; then
        kill "$spid" 2>/dev/null
        sr=124
    else
        wait "$spid"
        sr=$?
    fi
    if [ "$cr" -eq 0 ] && [ "$sr" -eq 0 ] && grep -q " ok" "$tmp/client.out" && grep -q " ok" "$tmp/server.out"; then
        PASS=$((PASS + 1))
        echo "  PASS  $name (two processes, port $port)"
        rm -rf "$tmp"
    else
        FAIL=$((FAIL + 1))
        echo "  FAIL  $name (server exit $sr, client exit $cr, port $port)"
        echo "    --- server.out"; sed 's/^/    /' "$tmp/server.out" 2>/dev/null | head -8
        echo "    --- server.err"; sed 's/^/    /' "$tmp/server.err" 2>/dev/null | head -8
        echo "    --- client.out"; sed 's/^/    /' "$tmp/client.out" 2>/dev/null | head -8
        echo "    --- client.err"; sed 's/^/    /' "$tmp/client.err" 2>/dev/null | head -8
        rm -rf "$tmp"
    fi
done
echo "  net tests: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
