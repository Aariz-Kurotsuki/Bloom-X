#!/usr/bin/env bash
set -euo pipefail

REPO="$(cd "$(dirname "$0")/../.." && pwd)"
OUT="$REPO/packaging/windows"

# Cross-compile binary for Windows
cd "$REPO/bloomx"
make clean
x86_64-w64-mingw32-gcc -O3 -std=c99 -D_POSIX_C_SOURCE=200809L \
    -Wno-unused-parameter -Wno-sign-compare \
    src/main.c src/error.c src/lexer.c src/parser.c \
    src/value.c src/env.c src/vm.c src/help.c \
    -o "$OUT/bloomx.exe" -lm -static

echo "Windows binary built: $OUT/bloomx.exe"

# Build the installer
makensis "$OUT/bloomx.nsi"
echo "Installer built: $OUT/BloomX-1.0.0-Setup.exe"
