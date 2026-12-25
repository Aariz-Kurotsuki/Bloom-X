#!/usr/bin/env bash
set -euo pipefail

BLOOMX_VERSION="1.5.1.0"
BLOOMX_BINARY="bloomx"

# ─── Colors ──────────────────────────────────────────────────────────────────
RED='\033[0;31m'; GREEN='\033[0;32m'; YELLOW='\033[1;33m'
CYAN='\033[0;36m'; BOLD='\033[1m'; RESET='\033[0m'

ok()   { echo -e "${GREEN}[✓]${RESET} $1"; }
warn() { echo -e "${YELLOW}[!]${RESET} $1"; }
fail() { echo -e "${RED}[✗]${RESET} $1"; exit 1; }
skip() { echo -e "${CYAN}[=]${RESET} $1"; }

# ─── Platform Detection ──────────────────────────────────────────────────────
PLATFORM="unknown"
OS="$(uname -s)"

case "$OS" in
    Linux) PLATFORM="linux" ;;
    Darwin) PLATFORM="macos" ;;
    *) PLATFORM="other" ;;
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
    ok "Uninstalling from user paths (--user)"
else
    INSTALL_PREFIX="/usr/local"
    if [ "$EUID" -ne 0 ]; then
        if command -v sudo &> /dev/null; then
            SUDO="sudo"
        else
            fail "No sudo available. Run with --user or as root."
        fi
    fi
    ok "Uninstalling from system paths"
fi

BIN_DIR="$INSTALL_PREFIX/bin"
LIB_DIR="$INSTALL_PREFIX/lib/bloomx"
SHARE_DIR="$INSTALL_PREFIX/share/bloomx"

# ─── Banner ──────────────────────────────────────────────────────────────────
echo ""
echo -e "${BOLD}╔══════════════════════════════════════════════════════════════╗${RESET}"
echo -e "${BOLD}║            BloomX Language Uninstaller                     ║${RESET}"
echo -e "${BOLD}╚══════════════════════════════════════════════════════════════╝${RESET}"
echo ""

# ─── Confirmation ──────────────────────────────────────────────────────────────
if [ "$USER_MODE" != true ]; then
    read -p "Remove BloomX from $INSTALL_PREFIX? [y/N] " confirm
    case "$confirm" in
        [Yy]*) ;;
        *) echo "Cancelled."; exit 0 ;;
    esac
    echo ""
fi

# ─── Binary ──────────────────────────────────────────────────────────────────
echo "→ Removing binary..."
if [ -f "$BIN_DIR/bloomx" ]; then
    $SUDO rm -f "$BIN_DIR/bloomx"
    ok "Binary removed → $BIN_DIR/bloomx"
else
    skip "Binary not found at $BIN_DIR/bloomx"
fi

# ─── Stdlib ────────────────────────────────────────────────────────────────────
echo ""
echo "→ Removing standard library..."
if [ -d "$LIB_DIR" ]; then
    $SUDO rm -rf "$LIB_DIR"
    ok "Stdlib removed → $LIB_DIR"
else
    skip "Stdlib not found at $LIB_DIR"
fi

# ─── Examples ──────────────────────────────────────────────────────────────────
echo ""
echo "→ Removing examples..."
if [ -d "$SHARE_DIR" ]; then
    $SUDO rm -rf "$SHARE_DIR"
    ok "Examples removed → $SHARE_DIR"
else
    skip "Examples not found at $SHARE_DIR"
fi

# ─── Desktop Integration (Linux only) ────────────────────────────────────────
if [ "$PLATFORM" = "linux" ]; then
    echo ""
    echo "→ Removing desktop integration..."

    if [ "$USER_MODE" = true ]; then
        MIME_DIR="$HOME/.local/share/mime/packages"
        APP_DIR="$HOME/.local/share/applications"
        ICON_BASE="$HOME/.local/share/icons/hicolor"
    else
        MIME_DIR="/usr/share/mime/packages"
        APP_DIR="/usr/share/applications"
        ICON_BASE="/usr/share/icons/hicolor"
    fi

    # MIME type
    if [ -f "$MIME_DIR/bloomx.xml" ]; then
        $SUDO rm -f "$MIME_DIR/bloomx.xml"
        ok "MIME definition removed"
    else
        skip "MIME definition not found"
    fi

    # Desktop entry
    if [ -f "$APP_DIR/bloomx.desktop" ]; then
        $SUDO rm -f "$APP_DIR/bloomx.desktop"
        ok "Desktop entry removed"
    else
        skip "Desktop entry not found"
    fi

    # Icons
    for size in 16 32 48 128 256; do
        icon_path="$ICON_BASE/${size}x${size}/mimetypes/text-x-bloomx.png"
        if [ -f "$icon_path" ]; then
            $SUDO rm -f "$icon_path"
        fi
    done

    # App icon
    if [ -f "$ICON_BASE/256x256/apps/bloomx.png" ]; then
        $SUDO rm -f "$ICON_BASE/256x256/apps/bloomx.png"
    fi
    ok "Icons removed"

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
    ok "System databases refreshed"
fi

# ─── Extension ─────────────────────────────────────────────────────────────────
echo ""
echo "→ Removing VSCode/VSCodium extension..."

for editor in codium code code-oss; do
    if command -v "$editor" &> /dev/null; then
        if $editor --list-extensions 2>/dev/null | grep -q "bloomx" 2>/dev/null; then
            $editor --uninstall-extension "bloomx" 2>/dev/null && ok "Extension removed → $editor" || warn "Extension removal failed for $editor"
        fi
    fi
done

# ─── Shell Completion ──────────────────────────────────────────────────────────
echo ""
echo "→ Removing shell completion..."

if [ -f /etc/bash_completion.d/bloomx ]; then
    $SUDO rm -f /etc/bash_completion.d/bloomx
    ok "Bash completion removed"
fi

if [ -f "$HOME/.local/share/bash-completion/completions/bloomx" ]; then
    rm -f "$HOME/.local/share/bash-completion/completions/bloomx"
    ok "User bash completion removed"
fi

# ─── PATH cleanup (user mode) ─────────────────────────────────────────────────
if [ "$USER_MODE" = true ]; then
    for rc in "$HOME/.bashrc" "$HOME/.zshrc"; do
        if [ -f "$rc" ]; then
            sed -i '/# BloomX PATH/d' "$rc" 2>/dev/null || true
            sed -i '/export PATH="\$HOME\/.local\/bin:\$PATH"/d' "$rc" 2>/dev/null || true
        fi
    done
    ok "PATH entries cleaned from shell rc files"
fi

# ─── Summary ─────────────────────────────────────────────────────────────────
echo ""
echo -e "${BOLD}══════════════════════════════════════════════════════════════${RESET}"
echo -e "${GREEN}${BOLD}  BloomX uninstalled cleanly${RESET}"
echo -e "${BOLD}══════════════════════════════════════════════════════════════${RESET}"
echo ""
ok "Done"
