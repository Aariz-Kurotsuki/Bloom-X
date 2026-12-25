#!/usr/bin/env bash
# tools/netbench/run.sh — cross-language loopback TCP benchmark.
#
# Every language implements the same two-phase protocol over 127.0.0.1:
#   Phase 1 (throughput): client streams <bytes> in 64 KiB writes, then a "K"
#     end marker; server counts to "K" and replies "K"; client times until
#     that ACK arrives.
#   Phase 2 (latency): <rounds> request/response round trips of a 64-byte
#     message that the server echoes unchanged; time per round trip.
#
# BloomX uses its real net.* framed layer (Package ACK protocol: PACKAGE
# frames streamed without per-package ACKs, one DONE + PACKAGE_LIST /
# TRANSFER_OK exchange per transfer, negotiated 64 KiB chunks, flush per
# round trip).  The other drivers use raw sockets with TCP_NODELAY — the
# "as fast as a socket gets" baseline.
#
# Usage: tools/netbench/run.sh [bytes] [rounds] [lang ...]
#   bytes default 33554432 (32 MiB), rounds default 2000
#   langs: bloomx c python node go ruby   (default: all available)
set -u

HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
BIN="${BLOOMX_BIN:-$ROOT/bloomx}"
BYTES="${1:-33554432}"
ROUNDS="${2:-2000}"
shift 2 2>/dev/null || shift $# 2>/dev/null
LANGS=("$@")
[ ${#LANGS[@]} -eq 0 ] && LANGS=(bloomx c python node go ruby)

WORK="$(mktemp -d "${TMPDIR:-/tmp}/bx_netbench.XXXXXX")"
trap 'rm -rf "$WORK"' EXIT

# Build the compiled drivers once.
if [ -x "$BIN" ]; then
    gcc -O2 -o "$WORK/bench_c" "$HERE/bench_net.c" 2>/dev/null || rm -f "$WORK/bench_c"
fi
if command -v go >/dev/null 2>&1; then
    (cd "$HERE" && GOCACHE="$WORK/gocache" GOFLAGS=-mod=mod go build -o "$WORK/bench_go" bench_net.go >/dev/null 2>&1) || rm -f "$WORK/bench_go"
fi

# Is anything listening on 127.0.0.1:$1?  Uses `ss` (netstat fallback), never a
# TCP connect probe — a probe would be accepted as the benchmark client!
listening() {
    if command -v ss >/dev/null 2>&1; then
        ss -Hltn "sport = :$1" 2>/dev/null | grep -q .
    else
        netstat -ltn 2>/dev/null | grep -q ":$1 "
    fi
}

run_one() { # lang label server_cmd_array... ; uses globals: server cmd arrays set by caller
    local lang="$1" label="$2" port
    for try in 1 2 3 4 5; do
        port=$(( 20000 + (RANDOM % 30000) ))
        listening "$port" || break
    done
    local srvlog="$WORK/$label.server.log" clilog="$WORK/$label.client.log"
    "${SRV[@]}" "$port" > "$srvlog" 2>&1 &
    local spid=$!
    # wait for the listener (up to ~4 s)
    local i=0
    while [ $i -lt 80 ]; do
        listening "$port" && break
        sleep 0.05
        i=$((i + 1))
    done
    "${CLI[@]}" "$port" "$BYTES" "$ROUNDS" > "$clilog" 2>&1
    local crc=$?
    # let the server finish, but never hang the table
    local w=0
    while kill -0 "$spid" 2>/dev/null && [ $w -lt 60 ]; do sleep 0.1; w=$((w + 1)); done
    kill "$spid" 2>/dev/null
    wait "$spid" 2>/dev/null

    local tp lat
    tp=$(awk '/^THROUGHPUT/ {printf "%s %s", $2, $3}' "$clilog")
    lat=$(awk '/^LATENCY/ {printf "%s %s", $2, $3}' "$clilog")
    local tp_b tp_t lat_n lat_t
    tp_b=$(echo "$tp" | awk '{print $1}')
    tp_t=$(echo "$tp" | awk '{print $2}')
    lat_n=$(echo "$lat" | awk '{print $1}')
    lat_t=$(echo "$lat" | awk '{print $2}')

    if [ -z "$tp_t" ] || [ -z "$lat_t" ] || [ "$crc" -ne 0 ]; then
        printf "%-10s FAILED (client exit %s)\n" "$label" "$crc"
        sed -n '1,4p' "$clilog" | sed 's/^/    /'
        sed -n '1,4p' "$srvlog" | sed 's/^/    srv: /'
        return 1
    fi
    awk -v label="$label" -v b="$tp_b" -v t="$tp_t" -v n="$lat_n" -v lt="$lat_t" 'BEGIN {
        mb = b / 1048576.0;
        printf "%-10s %8.0f MB/s  %8.2f ms  |  %8.1f us/round-trip  (%d round trips)\n", \
               label, mb / t, t * 1000.0, (lt * 1e6) / n, n;
    }'
}

declare -a SRV CLI
echo "loopback TCP benchmark: $BYTES bytes streamed, $ROUNDS round trips of 64 bytes"
echo "------------------------------------------------------------------------------"
for lang in "${LANGS[@]}"; do
    case "$lang" in
        bloomx)
            [ -x "$BIN" ] || { echo "bloomx     skipped (interpreter not built)"; continue; }
            SRV=("$BIN" "$HERE/bench_net.bx" server)
            CLI=("$BIN" "$HERE/bench_net.bx" client)
            run_one bloomx "bloomx"
            ;;
        c)
            [ -x "$WORK/bench_c" ] || { echo "c          skipped (gcc unavailable)"; continue; }
            SRV=("$WORK/bench_c" server)
            CLI=("$WORK/bench_c" client)
            run_one c "c"
            ;;
        python)
            command -v python3 >/dev/null 2>&1 || { echo "python     skipped"; continue; }
            SRV=(python3 "$HERE/bench_net.py" server)
            CLI=(python3 "$HERE/bench_net.py" client)
            run_one python "python"
            ;;
        node)
            command -v node >/dev/null 2>&1 || { echo "node       skipped"; continue; }
            SRV=(node "$HERE/bench_net.js" server)
            CLI=(node "$HERE/bench_net.js" client)
            run_one node "node"
            ;;
        go)
            [ -x "$WORK/bench_go" ] || { echo "go         skipped (go unavailable)"; continue; }
            SRV=("$WORK/bench_go" server)
            CLI=("$WORK/bench_go" client)
            run_one go "go"
            ;;
        ruby)
            command -v ruby >/dev/null 2>&1 || { echo "ruby       skipped"; continue; }
            SRV=(ruby "$HERE/bench_net.rb" server)
            CLI=(ruby "$HERE/bench_net.rb" client)
            run_one ruby "ruby"
            ;;
        *) echo "unknown language '$lang'" ;;
    esac
done
echo "------------------------------------------------------------------------------"
