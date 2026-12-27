#!/bin/bash
# 🏰 OBSIDIAN CITADEL — DEBIAN PACKAGE BUILDER (.deb)
# Builds the C++ binaries and packs them for Debian/Ubuntu/Linux Mint.

set -e
# Packaged files and dirs must not be group/world-writable, whatever the builder's umask
umask 022

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
VERSION=$(sed -n 's/^project(obsidian-citadel VERSION \([0-9.]*\).*/\1/p' "$SCRIPT_DIR/CMakeLists.txt")
BUILD_DIR="$SCRIPT_DIR/build_deb_tmp"
PKG_NAME="obsidian-citadel_${VERSION}_amd64"
PKG_ROOT="$BUILD_DIR/$PKG_NAME"

echo "═══════════════════════════════════════════════════════════════"
echo "  🏰  OBSIDIAN CITADEL — BUILDING DEBIAN PACKAGE v$VERSION"
echo "═══════════════════════════════════════════════════════════════"

rm -rf "$BUILD_DIR"
mkdir -p "$PKG_ROOT/DEBIAN" "$PKG_ROOT/usr/bin" "$PKG_ROOT/usr/local/bin" "$PKG_ROOT/etc/systemd/system" \
         "$PKG_ROOT/usr/share/polkit-1/actions" "$PKG_ROOT/usr/share/applications"

echo "[1/5] Building binaries..."
generator=()
command -v ninja >/dev/null 2>&1 && generator=(-G Ninja)
cmake -S "$SCRIPT_DIR" -B "$BUILD_DIR/build" "${generator[@]}" -DCMAKE_BUILD_TYPE=Release \
      -DCITADEL_BUILD_TESTS=OFF -DCMAKE_INSTALL_PREFIX=/opt/obsidian-citadel >/dev/null
cmake --build "$BUILD_DIR/build" --parallel
DESTDIR="$PKG_ROOT" cmake --install "$BUILD_DIR/build" --strip >/dev/null

echo "[2/5] Copying system services and security wrappers..."
cp "$SCRIPT_DIR/internal/systemd/citadel-hub.service" "$PKG_ROOT/etc/systemd/system/"
cp "$SCRIPT_DIR/internal/security/com.obsidian.citadel.policy" "$PKG_ROOT/usr/share/polkit-1/actions/"
install -m 755 "$SCRIPT_DIR/citadel-apply" "$PKG_ROOT/usr/local/bin/citadel-apply"
ln -s /opt/obsidian-citadel/bin/obsidian-citadel "$PKG_ROOT/usr/bin/obsidian-citadel"
ln -s /opt/obsidian-citadel/bin/obsidian-citadel-cli "$PKG_ROOT/usr/bin/obsidian-citadel-cli"

echo "[3/5] Setting up desktop integration..."
install -m 644 "$SCRIPT_DIR/data/obsidian-citadel.desktop" "$PKG_ROOT/usr/share/applications/"
install -D -m 644 "$SCRIPT_DIR/data/obsidian-citadel.svg" \
        "$PKG_ROOT/usr/share/icons/hicolor/scalable/apps/obsidian-citadel.svg"
install -D -m 644 "$SCRIPT_DIR/src/gui/icon-256.png" \
        "$PKG_ROOT/usr/share/icons/hicolor/256x256/apps/obsidian-citadel.png"

echo "[4/5] Creating DEBIAN package control metadata..."
cat << EOF > "$PKG_ROOT/DEBIAN/control"
Package: obsidian-citadel
Version: $VERSION
Section: admin
Priority: optional
Architecture: amd64
Maintainer: Jack <jack@phaze.world>
Depends: libqt6core6t64 | libqt6core6, libqt6gui6t64 | libqt6gui6, libqt6widgets6t64 | libqt6widgets6, libqt6dbus6t64 | libqt6dbus6, libqt6network6t64 | libqt6network6, qt6-qpa-plugins, util-linux, policykit-1 | polkitd
Recommends: fonts-noto-color-emoji, pipewire, lact
Description: Workstation mode switcher & control plane (Qt 6)
 Obsidian Citadel switches CPU governors, GPU power limits, systemd services
 and Docker Compose stacks across Gaming, Programming, AI+Dev, Red Team and
 Game Dev profiles, and keeps the machine in the chosen profile.
EOF

cat << 'EOF' > "$PKG_ROOT/DEBIAN/postinst"
#!/bin/sh
set -e
APP=/opt/obsidian-citadel
# Leftovers from the Python version
rm -rf "$APP/venv" "$APP/switcher" "$APP/services" "$APP/pkg" "$APP/internal" \
       "$APP/main.py" "$APP/citadel_cli.py" "$APP/citadel_tray.py" "$APP/requirements-hub.txt"
chmod -R go-w "$APP"
if [ -n "$SUDO_USER" ]; then
    home=$(getent passwd "$SUDO_USER" | cut -d: -f6)
    sed -i -e "s|CITADEL_CONFIG=.*\"|CITADEL_CONFIG=$home/obsidian-citadel.toml\"|" \
           -e "s|CITADEL_USER=.*\"|CITADEL_USER=$SUDO_USER\"|" /etc/systemd/system/citadel-hub.service
else
    echo "Set CITADEL_USER/CITADEL_CONFIG in /etc/systemd/system/citadel-hub.service for your desktop user."
fi
# Before the hub starts: it may go straight back to Red Team
"$APP/bin/citadel-tor-setup" || echo "Red Team mode won't work until Tor is set up; everything else does."
systemctl daemon-reload || true
systemctl enable citadel-hub.service || true
systemctl restart citadel-hub.service || true
update-desktop-database || true
gtk-update-icon-cache /usr/share/icons/hicolor/ || true
echo "🏰 Obsidian Citadel installed and control plane service started."
EOF
chmod 755 "$PKG_ROOT/DEBIAN/postinst"

cat << 'EOF' > "$PKG_ROOT/DEBIAN/prerm"
#!/bin/sh
set -e
if [ "$1" = "remove" ] || [ "$1" = "purge" ]; then
    systemctl stop citadel-hub.service || true
    systemctl disable citadel-hub.service || true
fi
EOF
chmod 755 "$PKG_ROOT/DEBIAN/prerm"

echo "[5/5] Building package file..."
dpkg-deb --root-owner-group --build "$PKG_ROOT" "$SCRIPT_DIR/$PKG_NAME.deb"
rm -rf "$BUILD_DIR"

echo ""
echo "═══════════════════════════════════════════════════════════════"
echo "  ✅ SUCCESS: Package built at:"
echo "     $SCRIPT_DIR/$PKG_NAME.deb"
echo ""
echo "  To test install:"
echo "     sudo apt install $SCRIPT_DIR/$PKG_NAME.deb"
echo "═══════════════════════════════════════════════════════════════"
