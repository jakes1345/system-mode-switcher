#!/bin/bash
set -e

APP_DIR="/opt/obsidian-citadel"
DESKTOP_FILE="/usr/share/applications/obsidian-citadel.desktop"
ICON_DIR="/usr/share/icons/hicolor"

echo "=== 🛡️ Obsidian Citadel — Installer ==="

# Check root elevation
if [ "$EUID" -ne 0 ]; then
    echo "Root privileges are required to install Citadel system services."
    echo ""
    echo "Please run with sudo:"
    echo "  sudo ./install.sh"
    echo "  curl -fsSL https://github.com/jakes1345/system-mode-switcher/raw/master/install.sh | sudo bash"
    exit 1
fi

REAL_USER="${SUDO_USER:-$USER}"
REAL_HOME=$(getent passwd "$REAL_USER" | cut -d: -f6)

# Determine script directory
SCRIPT_DIR="$(cd "$(dirname "$0")" 2>/dev/null && pwd || echo "")"

# If run via curl pipe or SCRIPT_DIR isn't a checkout, fetch the repository
TMP_REPO=""
if [ ! -f "$SCRIPT_DIR/CMakeLists.txt" ] || [ ! -d "$SCRIPT_DIR/src" ]; then
    echo "[0/5] Fetching latest Citadel source from GitHub..."
    TMP_REPO=$(mktemp -d /tmp/citadel-install-repo.XXXXXX)
    if command -v git >/dev/null 2>&1; then
        git clone --depth 1 https://github.com/jakes1345/system-mode-switcher.git "$TMP_REPO/src" 2>/dev/null || true
    fi
    if [ ! -f "$TMP_REPO/src/CMakeLists.txt" ]; then
        rm -rf "$TMP_REPO/src"
        mkdir -p "$TMP_REPO/src"
        curl -fsSL https://github.com/jakes1345/system-mode-switcher/archive/refs/heads/master.tar.gz \
            | tar -xz -C "$TMP_REPO/src" --strip-components=1
    fi
    SCRIPT_DIR="$TMP_REPO/src"
fi

# Build and install the binaries (root-owned: the hub runs them as root)
echo "[1/5] Building and installing to $APP_DIR..."
bash "$SCRIPT_DIR/internal/deploy/install_app.sh" "$SCRIPT_DIR" "$APP_DIR"
ln -sf "$APP_DIR/bin/obsidian-citadel" /usr/local/bin/obsidian-citadel
ln -sf "$APP_DIR/bin/obsidian-citadel-cli" /usr/local/bin/obsidian-citadel-cli

# Desktop entry and icons
echo "[2/5] Installing desktop entry and icons..."
install -m 644 "$SCRIPT_DIR/data/obsidian-citadel.desktop" "$DESKTOP_FILE"
install -D -m 644 "$SCRIPT_DIR/data/obsidian-citadel.svg" "$ICON_DIR/scalable/apps/obsidian-citadel.svg"
install -D -m 644 "$SCRIPT_DIR/src/gui/icon-256.png" "$ICON_DIR/256x256/apps/obsidian-citadel.png"
gtk-update-icon-cache "$ICON_DIR" 2>/dev/null || true
update-desktop-database 2>/dev/null || true

# Security & Services
echo "[3/5] Deploying Polkit policy & Citadel control plane..."
mkdir -p /usr/share/polkit-1/actions/
install -m 644 -o root -g root "$SCRIPT_DIR/internal/security/com.obsidian.citadel.policy" /usr/share/polkit-1/actions/
install -m 755 -o root -g root "$SCRIPT_DIR/citadel-apply" /usr/local/bin/citadel-apply

install -m 644 -o root -g root "$SCRIPT_DIR/internal/systemd/citadel-hub.service" /etc/systemd/system/
sed -i -e "s|CITADEL_CONFIG=.*\"|CITADEL_CONFIG=$REAL_HOME/obsidian-citadel.toml\"|" \
       -e "s|CITADEL_USER=.*\"|CITADEL_USER=$REAL_USER\"|" /etc/systemd/system/citadel-hub.service

# Before the hub starts: it may go straight back to Red Team
"$APP_DIR/bin/citadel-tor-setup" || echo "  Red Team mode won't work until Tor is set up; everything else does."

echo "[4/5] Starting the hub..."
systemctl daemon-reload 2>/dev/null || true
systemctl enable citadel-hub.service 2>/dev/null || true
systemctl restart citadel-hub.service 2>/dev/null || true

# Config
echo "[5/5] Setting up user configuration..."
CONFIG_SRC="$REAL_HOME/obsidian-citadel.toml"
OLD_CONFIG="$REAL_HOME/system-mode-switcher.toml"
if [ -f "$OLD_CONFIG" ] && [ ! -f "$CONFIG_SRC" ]; then
    echo "  Migrating config from $OLD_CONFIG -> $CONFIG_SRC"
    cp "$OLD_CONFIG" "$CONFIG_SRC"
    chown "$REAL_USER": "$CONFIG_SRC"
elif [ -f "$CONFIG_SRC" ]; then
    echo "  Config already exists at $CONFIG_SRC — keeping it."
else
    echo "  No config found. App will use built-in defaults."
fi

# Cleanup temp checkout if created
[ -n "$TMP_REPO" ] && rm -rf "$TMP_REPO"

echo ""
echo "=== ✅ Obsidian Citadel Installation Complete! ==="
echo "Control plane: $(systemctl is-active citadel-hub.service 2>/dev/null || echo unknown)"
echo "Dashboard:     launch 'Obsidian Citadel' from your app menu, or run: obsidian-citadel"
echo "Tray only:     obsidian-citadel --tray"
echo "CLI:           obsidian-citadel-cli status"
echo "Hub log:       /var/log/obsidian-citadel/citadel.log  (or: journalctl -u citadel-hub)"
echo "Note: the hub runs the binaries in $APP_DIR — re-run this installer after changing the source."
