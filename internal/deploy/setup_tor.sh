#!/bin/bash
# Open the two local ports Red Team mode sends traffic to in Tor's config.
#
#   setup_tor.sh [torrc] [defaults torrc]
#
# The installers run it, and install it as /opt/obsidian-citadel/bin/citadel-tor-setup:
# run that as root if you install Tor after Citadel. It only adds lines, only for a
# port that isn't there yet, and only if Tor accepts the result.
set -euo pipefail

TORRC=${1:-/etc/tor/torrc}
DEFAULTS=${2:-/usr/share/tor/tor-service-defaults-torrc}
[ -e "$DEFAULTS" ] || DEFAULTS=/dev/null

die() { echo "citadel-tor-setup: $*" >&2; exit 1; }

if ! command -v tor >/dev/null 2>&1; then
    echo "Tor is not installed. Red Team mode needs it: install it, then run citadel-tor-setup."
    exit 0
fi
[ -w "$TORRC" ] || die "cannot write $TORRC (it must exist, and this must run as root)"

# Tor's own reading of the config, so comments, spelling and included files count as they do for Tor
config=$(tor --defaults-torrc "$DEFAULTS" -f "$TORRC" --dump-config full 2>/dev/null) \
    || die "Tor rejects $TORRC as it is; not changed. See: tor -f $TORRC --verify-config"

add=""
for want in TransPort:9040 DNSPort:5353; do
    name=${want%:*} port=${want#*:}
    grep -qE "^$name (127\.0\.0\.1:|0\.0\.0\.0:|localhost:)?$port( |\$)" <<<"$config" || add+="$name 127.0.0.1:$port"$'\n'
done
if [ -z "$add" ]; then
    echo "Tor already has the ports Red Team mode uses."
    exit 0
fi
add=$'\n# Added by Obsidian Citadel: Red Team mode sends TCP and DNS here\n'$add

try=$(mktemp)
trap 'rm -f "$try"' EXIT
{ cat "$TORRC"; printf '%s' "$add"; } > "$try"
tor --defaults-torrc "$DEFAULTS" -f "$try" --verify-config >/dev/null 2>&1 \
    || die "Tor would reject $TORRC with Red Team's ports added (is one switched off there?); not changed"
printf '%s' "$add" >> "$TORRC"
echo "Added to $TORRC:"
grep -v '^$' <<<"$add" | sed 's/^/  /'

# A stopped Tor reads the file when it starts
for unit in tor@default.service tor.service; do
    systemctl is-active -q "$unit" 2>/dev/null || continue
    systemctl reload "$unit" || echo "Could not reload $unit; restart it to open the ports." >&2
    break
done
