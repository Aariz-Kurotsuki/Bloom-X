#!/usr/bin/env bash
set -euo pipefail

REPO="$(cd "$(dirname "$0")/../.." && pwd)"
BUILD="$REPO/packaging/appimage/BloomX.AppDir"

# 1. Build the binary
cd "$REPO/bloomx"
make clean && make

# 2. Create AppDir structure
mkdir -p "$BUILD/usr/bin"
mkdir -p "$BUILD/usr/lib/bloomx/stdlib"
mkdir -p "$BUILD/usr/share/icons/hicolor/256x256/apps"
mkdir -p "$BUILD/usr/share/applications"

# 3. Copy files
cp bloomx "$BUILD/usr/bin/bloomx"
cp -r stdlib/* "$BUILD/usr/lib/bloomx/stdlib/"
cp assets/icons/text-x-bloomx-256.png "$BUILD/usr/share/icons/hicolor/256x256/apps/bloomx.png"
cp assets/icons/text-x-bloomx-256.png "$BUILD/bloomx.png"

# 4. Desktop entry
cat > "$BUILD/usr/share/applications/bloomx.desktop" << EOF
[Desktop Entry]
Name=BloomX
Comment=BloomX Programming Language
Exec=bloomx %F
Icon=bloomx
Terminal=true
Type=Application
MimeType=text/x-bloomx;
Categories=Development;
EOF

cp "$BUILD/usr/share/applications/bloomx.desktop" "$BUILD/bloomx.desktop"

# 5. AppRun — entrypoint script
cat > "$BUILD/AppRun" << 'EOF'
#!/usr/bin/env bash
HERE="$(dirname "$(readlink -f "$0")")"
export BLOOMX_STDLIB="$HERE/usr/lib/bloomx/stdlib"

if [ "${1:-}" = "--install" ]; then
    mkdir -p "$HOME/.local/bin"
    cp "$APPIMAGE" "$HOME/.local/bin/bloomx"
    chmod +x "$HOME/.local/bin/bloomx"
    SHELL_RC="$HOME/.bashrc"
    [ -n "${ZSH_VERSION:-}" ] && SHELL_RC="$HOME/.zshrc"
    if ! grep -q 'local/bin' "$SHELL_RC" 2>/dev/null; then
        echo 'export PATH="$HOME/.local/bin:$PATH"' >> "$SHELL_RC"
        echo "Added ~/.local/bin to PATH in $SHELL_RC"
        echo "Run: source $SHELL_RC"
    fi
    echo "[✓] BloomX installed globally"
    echo "    Run: bloomx file.bx"
    exit 0
fi

if [ "${1:-}" = "--uninstall" ]; then
    rm -f "$HOME/.local/bin/bloomx"
    echo "[✓] BloomX removed"
    exit 0
fi

exec "$HERE/usr/bin/bloomx" "$@"
EOF
chmod +x "$BUILD/AppRun"

# 6. Build AppImage
cd "$REPO/packaging/appimage"
./appimagetool-x86_64.AppImage BloomX.AppDir BloomX-1.0.0-x86_64.AppImage

echo "Done: packaging/appimage/BloomX-1.0.0-x86_64.AppImage"
