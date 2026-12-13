#!/bin/bash
# Install autoswap desktop icon on Linux
# Usage: ./install-desktop.sh

set -e

PROJECT_DIR="$(cd "$(dirname "$0")/../.." && pwd)"
DESKTOP_FILE="$PROJECT_DIR/packaging/linux/autoswap.desktop"
BIN="$PROJECT_DIR/build/autoswap"

echo "=== autoswap desktop installer ==="

# 1. Make sure the binary exists
if [ ! -x "$BIN" ]; then
    echo "ERROR: Build binary not found at $BIN"
    echo "Build it first: cmake --build build"
    exit 1
fi

# 2. Update the .desktop file with the absolute path to the binary
sed -i "s|^Exec=.*|Exec=$BIN run --profile daily|" "$DESKTOP_FILE"

# 3. Install to applications menu (available in app launcher)
mkdir -p "$HOME/.local/share/applications"
cp "$DESKTOP_FILE" "$HOME/.local/share/applications/autoswap.desktop"
chmod +x "$HOME/.local/share/applications/autoswap.desktop"
echo "Installed app menu entry: ~/.local/share/applications/autoswap.desktop"

# 4. Install to desktop (icon appears on desktop)
mkdir -p "$HOME/Desktop"
cp "$DESKTOP_FILE" "$HOME/Desktop/autoswap.desktop"
chmod +x "$HOME/Desktop/autoswap.desktop"
echo "Installed desktop icon: ~/Desktop/autoswap.desktop"

# 5. Try to make desktop environment show the icon
if command -v gio >/dev/null 2>&1; then
    gio set "$HOME/Desktop/autoswap.desktop" metadata::trusted true 2>/dev/null || true
fi

echo ""
echo "Done! You should now see an 'autoswap' icon on your desktop."
echo "Click it to start autoswap (it runs in a terminal window)."
echo ""
echo "To uninstall: remove ~/.local/share/applications/autoswap.desktop and ~/Desktop/autoswap.desktop"
