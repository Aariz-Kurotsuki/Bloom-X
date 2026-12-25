#!/usr/bin/env bash
# tools/run_lsp_tests.sh — protocol tests for the BloomX language server.
#
# Drives ./bloomx-lsp over stdio (Content-Length framed JSON-RPC) through
# initialize, diagnostics (didOpen/didChange/didClose), hover, completion,
# unknown method, and shutdown/exit.  Needs python3 for the JSON client.
#
# Usage: tools/run_lsp_tests.sh      (BLOOMX_LSP_BIN overrides the binary path)
set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BIN="${BLOOMX_LSP_BIN:-$ROOT/bloomx-lsp}"

if [ ! -x "$BIN" ]; then
    echo "run_lsp_tests: language server not found at $BIN (run make first)" >&2
    exit 1
fi
if ! command -v python3 >/dev/null 2>&1; then
    echo "run_lsp_tests: python3 is required to run the JSON-RPC client" >&2
    exit 1
fi

exec python3 "$ROOT/tools/test_lsp.py" "$BIN"
