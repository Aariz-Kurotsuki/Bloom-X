#!/usr/bin/env bash
set -euo pipefail

BLOOMX_VERSION="1.5.1.0"
BLOOMX_BINARY="bloomx"
REPO_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

# ─── Colors ──────────────────────────────────────────────────────────────────
RED='\033[0;31m'; GREEN='\033[0;32m'; YELLOW='\033[1;33m'
CYAN='\033[0;36m'; BOLD='\033[1m'; RESET='\033[0m'

ok()   { echo -e "${GREEN}[✓]${RESET} $1"; }
warn() { echo -e "${YELLOW}[!]${RESET} $1"; }
fail() { echo -e "${RED}[✗]${RESET} $1"; exit 1; }
skip() { echo -e "${CYAN}[=]${RESET} $1"; }

# ─── Platform Detection ──────────────────────────────────────────────────────
PLATFORM="unknown"
ARCH="$(uname -m)"
OS="$(uname -s)"

case "$OS" in
    Linux)
        PLATFORM="linux"
        ;;
    Darwin)
        PLATFORM="macos"
        if [ "$ARCH" = "arm64" ]; then
            HOMEBREW_PREFIX="/opt/homebrew"
        else
            HOMEBREW_PREFIX="/usr/local"
        fi
        ;;
    MINGW*|MSYS*|CYGWIN*)
        PLATFORM="windows"
        ;;
    *)
        fail "Unsupported OS: $OS. Use WSL for Windows."
        ;;
esac

# ─── Install Mode ────────────────────────────────────────────────────────────
USER_MODE=false
SUDO=""
for arg in "$@"; do
    case "$arg" in
        --user) USER_MODE=true ;;
    esac
done

if [ "$USER_MODE" = true ]; then
    INSTALL_PREFIX="$HOME/.local"
    ok "User-mode install (--user)"
else
    INSTALL_PREFIX="/usr/local"
    if [ "$EUID" -ne 0 ]; then
        if command -v sudo &> /dev/null; then
            SUDO="sudo"
        else
            warn "No sudo available. Falling back to --user mode."
            USER_MODE=true
            INSTALL_PREFIX="$HOME/.local"
        fi
    fi
fi

BIN_DIR="$INSTALL_PREFIX/bin"
LIB_DIR="$INSTALL_PREFIX/lib/bloomx"
SHARE_DIR="$INSTALL_PREFIX/share/bloomx"

# ─── Banner ──────────────────────────────────────────────────────────────────
echo ""
echo -e "${BOLD}╔══════════════════════════════════════════════════════════════╗${RESET}"
echo -e "${BOLD}║              BloomX Language Installer                     ║${RESET}"
echo -e "${BOLD}╚══════════════════════════════════════════════════════════════╝${RESET}"
echo ""

# ─── Dependencies ────────────────────────────────────────────────────────────
echo "→ Checking dependencies..."
if ! command -v gcc &> /dev/null; then fail "gcc not found. Please install gcc."; fi
if ! command -v make &> /dev/null; then fail "make not found. Please install make."; fi
ok "gcc, make found"

# ─── Build ───────────────────────────────────────────────────────────────────
echo ""
echo "→ Building BloomX from source..."
if [ -f "$REPO_DIR/bloomx/src/main.c" ]; then
    (cd "$REPO_DIR/bloomx" && make clean && make) || fail "Build failed"
    ok "Build successful"
else
    fail "Source files not found in $REPO_DIR/bloomx/src/"
fi

# ─── Binary ──────────────────────────────────────────────────────────────────
echo ""
echo "→ Installing binary..."
$SUDO mkdir -p "$BIN_DIR"

BINARY_SRC="$REPO_DIR/bloomx/bloomx"
if [ ! -f "$BINARY_SRC" ]; then fail "Built binary not found: $BINARY_SRC"; fi

if [ -f "$BIN_DIR/bloomx" ] && cmp -s "$BINARY_SRC" "$BIN_DIR/bloomx"; then
    skip "Binary already up to date"
else
    $SUDO install -m 755 "$BINARY_SRC" "$BIN_DIR/bloomx"
    ok "Binary installed → $BIN_DIR/bloomx"
fi

# Verify
if ! command -v bloomx &> /dev/null; then
    if [ "$USER_MODE" = true ] && [[ ":$PATH:" != *":$BIN_DIR:"* ]]; then
        warn "$BIN_DIR is not in PATH"
        echo "    Add this to your shell rc file:"
        echo "      export PATH=\"\$PATH:$BIN_DIR\""
    fi
fi
ok "bloomx available in PATH"

# ─── Stdlib ──────────────────────────────────────────────────────────────────
echo ""
echo "→ Installing standard library..."
$SUDO mkdir -p "$LIB_DIR/stdlib"

if [ -d "$REPO_DIR/bloomx/stdlib" ]; then
    $SUDO cp -r "$REPO_DIR/bloomx/stdlib/"*.bx "$LIB_DIR/stdlib/" 2>/dev/null || true
fi

STD_COUNT=$(find "$LIB_DIR/stdlib" -name "*.bx" | wc -l)
ok "Stdlib installed → $LIB_DIR/stdlib ($STD_COUNT files)"
ok "Use:  resonate \"stdlib/io.bx\"  in your scripts"

# ─── Examples ────────────────────────────────────────────────────────────────
echo ""
echo "→ Installing examples..."
$SUDO mkdir -p "$SHARE_DIR/examples"
$SUDO cp -r "$REPO_DIR/bloomx/examples/"* "$SHARE_DIR/examples/" 2>/dev/null || true
ok "Examples installed → $SHARE_DIR/examples"

# ─── Desktop Integration (Linux only) ────────────────────────────────────────
if [ "$PLATFORM" = "linux" ]; then
    echo ""
    echo "→ Registering desktop integration..."

    # MIME type
    MIME_DIR=""
    if [ "$USER_MODE" = true ]; then
        MIME_DIR="$HOME/.local/share/mime/packages"
        APP_DIR="$HOME/.local/share/applications"
        ICON_DIR="$HOME/.local/share/icons/hicolor"
    else
        MIME_DIR="/usr/share/mime/packages"
        APP_DIR="/usr/share/applications"
        ICON_DIR="/usr/share/icons/hicolor"
    fi

    $SUDO mkdir -p "$MIME_DIR"
    if [ -f "$REPO_DIR/bloomx/assets/mime/bloomx.xml" ]; then
        $SUDO cp "$REPO_DIR/bloomx/assets/mime/bloomx.xml" "$MIME_DIR/bloomx.xml"
    else
        $SUDO tee "$MIME_DIR/bloomx.xml" > /dev/null << 'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<mime-info xmlns="http://www.freedesktop.org/standards/shared-mime-info">
  <mime-type type="text/x-bloomx">
    <comment>BloomX source file</comment>
    <icon name="text-x-bloomx"/>
    <glob pattern="*.bx"/>
  </mime-type>
</mime-info>
EOF
    fi
    ok "MIME type registered → *.bx → text/x-bloomx"

    # Desktop entry
    $SUDO mkdir -p "$APP_DIR"
    $SUDO tee "$APP_DIR/bloomx.desktop" > /dev/null << EOF
[Desktop Entry]
Name=BloomX
Comment=BloomX Programming Language
Exec=$BIN_DIR/bloomx %F
Icon=text-x-bloomx
Terminal=true
Type=Application
MimeType=text/x-bloomx;
Categories=Development;Programming;
EOF
    ok "Desktop entry → $APP_DIR/bloomx.desktop"

    # Icons
    if [ -d "$REPO_DIR/bloomx/assets/icons" ]; then
        for size in 16 32 48 128 256; do
            if [ -f "$REPO_DIR/bloomx/assets/icons/text-x-bloomx-${size}.png" ]; then
                $SUDO mkdir -p "$ICON_DIR/${size}x${size}/mimetypes"
                $SUDO cp "$REPO_DIR/bloomx/assets/icons/text-x-bloomx-${size}.png" \
                    "$ICON_DIR/${size}x${size}/mimetypes/text-x-bloomx.png"
            fi
        done
    fi

    # Branding logo for app icon
    if [ -f "$REPO_DIR/bloomx/assets/branding/logo.png" ]; then
        $SUDO mkdir -p "$ICON_DIR/256x256/apps"
        $SUDO cp "$REPO_DIR/bloomx/assets/branding/logo.png" "$ICON_DIR/256x256/apps/bloomx.png"
    fi

    # Update databases
    if [ "$USER_MODE" = true ]; then
        update-mime-database "$HOME/.local/share/mime" 2>/dev/null || true
        gtk-update-icon-cache -f -t "$HOME/.local/share/icons/hicolor" 2>/dev/null || true
        update-desktop-database "$HOME/.local/share/applications" 2>/dev/null || true
    else
        $SUDO update-mime-database /usr/share/mime 2>/dev/null || true
        $SUDO gtk-update-icon-cache -f -t /usr/share/icons/hicolor 2>/dev/null || true
        $SUDO update-desktop-database /usr/share/applications 2>/dev/null || true
    fi
    ok "Icon databases updated"
fi

# ─── Extension ─────────────────────────────────────────────────────────────────
echo ""
echo "→ Installing VSCode/VSCodium extension..."

VSIX_FILE="$REPO_DIR/bloomx-extension/bloomx-language-0.0.7.vsix"
EDITOR_FOUND=""

for editor in codium code code-oss; do
    if command -v "$editor" &> /dev/null; then
        EDITOR_FOUND="$editor"
        break
    fi
done

if [ -n "$EDITOR_FOUND" ]; then
    if [ -f "$VSIX_FILE" ]; then
        $EDITOR_FOUND --install-extension "$VSIX_FILE" --force 2>/dev/null && ok "Extension installed → $EDITOR_FOUND" || warn "Extension install failed for $EDITOR_FOUND"
    else
        warn "No .vsix file found at $VSIX_FILE"
    fi
else
    skip "No compatible editor found (codium/code/code-oss) — extension skipped"
fi

# ─── Shell Completion ────────────────────────────────────────────────────────
echo ""
echo "→ Installing shell completion..."

if [ "$PLATFORM" = "linux" ] || [ "$PLATFORM" = "macos" ]; then
    if [ "$USER_MODE" = true ]; then
        mkdir -p "$HOME/.local/share/bash-completion/completions"
        cat > "$HOME/.local/share/bash-completion/completions/bloomx" << 'EOF'
_bloomx_complete() {
    local cur="${COMP_WORDS[COMP_CWORD]}"
    COMPREPLY=($(compgen -f -X '!*.bx' -- "$cur"))
}
complete -F _bloomx_complete bloomx
EOF
        ok "Bash completion → ~/.local/share/bash-completion/completions/bloomx"
    else
        $SUDO mkdir -p /etc/bash_completion.d
        $SUDO tee /etc/bash_completion.d/bloomx > /dev/null << 'EOF'
_bloomx_complete() {
    local cur="${COMP_WORDS[COMP_CWORD]}"
    COMPREPLY=($(compgen -f -X '!*.bx' -- "$cur"))
}
complete -F _bloomx_complete bloomx
EOF
        ok "Bash completion → /etc/bash_completion.d/bloomx"
    fi
fi

# ─── PATH for --user mode ────────────────────────────────────────────────────
if [ "$USER_MODE" = true ]; then
    if [[ ":$PATH:" != *":$HOME/.local/bin:"* ]]; then
        echo ""
        warn "$HOME/.local/bin is not in your PATH"
        for rc in "$HOME/.bashrc" "$HOME/.zshrc"; do
            if [ -f "$rc" ] && ! grep -q "# BloomX PATH" "$rc" 2>/dev/null; then
                echo "" >> "$rc"
                echo "# BloomX PATH" >> "$rc"
                echo 'export PATH="$HOME/.local/bin:$PATH"' >> "$rc"
                ok "Added PATH to $rc"
            fi
        done
        warn "Restart your shell or run: source ~/.bashrc (or ~/.zshrc)"
    fi
fi

# ─── Summary ─────────────────────────────────────────────────────────────────
echo ""
echo -e "${BOLD}══════════════════════════════════════════════════════════════${RESET}"
echo -e "${GREEN}${BOLD}  BloomX $BLOOMX_VERSION installed successfully${RESET}"
echo -e "${BOLD}══════════════════════════════════════════════════════════════${RESET}"
echo ""
echo "  Run:   bloomx --help"
echo "  REPL:  bloomx"
echo "  File:  bloomx script.bx"
echo ""
echo "  Stdlib: $LIB_DIR/stdlib"
echo "  Examples: $SHARE_DIR/examples"
echo ""

if [ "$PLATFORM" = "linux" ]; then
    echo "  .bx files now recognized as text/x-bloomx"
fi

echo ""
ok "Done"
