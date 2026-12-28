#!/bin/bash
# Build the C++ binaries and install them into APP_DIR.
#
#   install_app.sh <source checkout> <app dir>
#
# Run as root (install.sh does), everything under APP_DIR ends up root-owned and
# not group/world-writable: the hub runs this code as root, so the desktop user
# must not be able to edit it. The build itself runs as the invoking user when
# started through sudo, so the checkout doesn't fill up with root-owned files.
set -euo pipefail

SRC="$1"
APP_DIR="$2"
BUILD="$SRC/build-release"

missing=()
for tool in cmake g++ pkg-config; do
    command -v "$tool" >/dev/null 2>&1 || missing+=("$tool")
done
pkg-config --exists Qt6Widgets Qt6DBus Qt6Network 2>/dev/null || missing+=("Qt 6 development files")
if [ ${#missing[@]} -gt 0 ]; then
    echo "Missing build dependencies: ${missing[*]}" >&2
    echo "On Debian/Ubuntu/Mint: sudo apt install cmake g++ ninja-build pkg-config qt6-base-dev" >&2
    exit 1
fi

as_builder=()
if [ "$(id -u)" -eq 0 ] && [ -n "${SUDO_USER:-}" ] && [ "$(stat -c %U "$SRC")" = "$SUDO_USER" ]; then
    as_builder=(sudo -u "$SUDO_USER")
fi
generator=()
command -v ninja >/dev/null 2>&1 && generator=(-G Ninja)

"${as_builder[@]}" cmake -S "$SRC" -B "$BUILD" "${generator[@]}" -DCMAKE_BUILD_TYPE=Release \
    -DCITADEL_BUILD_TESTS=OFF -DCMAKE_INSTALL_PREFIX="$APP_DIR" >/dev/null
"${as_builder[@]}" cmake --build "$BUILD" --parallel

# Drop what the Python version installed (code, venv) before installing the binaries
rm -rf "$APP_DIR"/switcher "$APP_DIR"/services "$APP_DIR"/pkg "$APP_DIR"/internal "$APP_DIR"/venv \
       "$APP_DIR"/main.py "$APP_DIR"/citadel_cli.py "$APP_DIR"/citadel_tray.py "$APP_DIR"/requirements-hub.txt
mkdir -p "$APP_DIR"
cmake --install "$BUILD" --strip >/dev/null

if [ "$(id -u)" -eq 0 ]; then
    chown -R root:root "$APP_DIR"
fi
chmod -R go-w "$APP_DIR"
