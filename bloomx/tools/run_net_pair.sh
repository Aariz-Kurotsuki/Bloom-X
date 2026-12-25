#!/usr/bin/env bash
# tools/run_net_pair.sh — two-process loopback test: a BloomX server process and
# a BloomX client process talk to each other over 127.0.0.1.
#
# Covers what a single-process script cannot: both ends genuinely concurrent,
# so blocking net.flush() (and the stdlib net_send_all / net_send_file
# wrappers) complete while the peer is reading, and a dropped frame is
# retransmitted across processes.
#
# Usage: tools/run_net_pair.sh            (uses ./bloomx, or $BLOOMX_BIN)
set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BIN="${BLOOMX_BIN:-$ROOT/bloomx}"
if [ ! -x "$BIN" ]; then
    echo "run_net_pair: interpreter not found at $BIN (run make first)" >&2
    exit 1
fi

TMP="$(mktemp -d "${TMPDIR:-/tmp}/bx_net_pair.XXXXXX")"
cleanup() { rm -rf "$TMP"; }
trap cleanup EXIT

SRC="$TMP/bx_pair_src.txt"
DST="$TMP/bx_pair_dst.txt"
# 60000 bytes of deterministic text, built without relying on python or seq
awk 'BEGIN{s="0123456789abcdef"; for(i=0;i<3750;i++) printf "%s", s}' > "$SRC"
if [ "$(wc -c < "$SRC")" -ne 60000 ]; then
    echo "run_net_pair: could not create the 60000-byte test file" >&2
    exit 1
fi

OK=0
for attempt in 1 2 3 4 5; do
    PORT=$(( 20000 + (RANDOM % 30000) ))
    "$BIN" "$ROOT/tools/net_pair_server.bx" "$PORT" "$DST" > "$TMP/server.out" 2> "$TMP/server.err" &
    SPID=$!
    sleep 0.4
    "$BIN" "$ROOT/tools/net_pair_client.bx" "$PORT" "$SRC" > "$TMP/client.out" 2> "$TMP/client.err"
    CR=$?
    wait "$SPID"
    SR=$?
    if [ "$CR" -eq 0 ] && [ "$SR" -eq 0 ]; then
        OK=1
        break
    fi
    # A port collision shows up as a bind error on the server; retry another port.
    if grep -q "cannot bind" "$TMP/server.err" 2>/dev/null; then
        continue
    fi
    break
done

if [ "$OK" -eq 1 ] && grep -q "server pair ok" "$TMP/server.out" && grep -q "client pair ok" "$TMP/client.out"; then
    if cmp -s "$SRC" "$DST"; then
        echo "net pair ok (two processes, port $PORT, 60000-byte file identical)"
        exit 0
    fi
    echo "run_net_pair: received file differs from the sent file" >&2
fi
echo "run_net_pair: FAILED (server exit $SR, client exit $CR)" >&2
echo "--- server.out"; cat "$TMP/server.out" 2>/dev/null
echo "--- server.err"; cat "$TMP/server.err" 2>/dev/null
echo "--- client.out"; cat "$TMP/client.out" 2>/dev/null
echo "--- client.err"; cat "$TMP/client.err" 2>/dev/null
exit 1
