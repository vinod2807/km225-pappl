#!/usr/bin/env bash
# Install the official Konica Minolta 225i/206 Linux driver data and km225-pappl.
# Bootc-safe: /usr is immutable, so runtime files live under /var and the
# systemd unit is installed in /etc/systemd/system.
# Usage: sudo ./install.sh /path/to/BH225iGDILinux_201MU.zip /path/to/km225-pappl
set -euo pipefail

ZIP=${1:?usage: $0 driver.zip /path/to/km225-pappl}
BIN=${2:?usage: $0 driver.zip /path/to/km225-pappl}
HERE=$(cd "$(dirname "$0")" && pwd)
WORK=$(mktemp -d /var/tmp/km225-install.XXXXXX)
trap 'rm -rf "$WORK"' EXIT

unzip -q "$ZIP" -d "$WORK"
RPM=$(find "$WORK" -path '*/For_x86_64/*.rpm' -print -quit)
[ -n "$RPM" ] || { echo "no x86_64 RPM in $ZIP" >&2; exit 1; }
mkdir -p "$WORK/rpm"
(cd "$WORK/rpm" && rpm2cpio "$RPM" | cpio -idm --quiet)

ROOT=/var/lib/km225-pappl
DRIVER=$ROOT/driver
install -d -m 0755 "$ROOT/bin" "$DRIVER" "$ROOT/cache"
cp -a "$WORK"/rpm/usr/lib/cups/filter/KonicaMinolta/245igdi/. "$DRIVER/"
PPD_SRC=$(find "$WORK/rpm/usr/share/cups/model/KonicaMinolta" -name '225igdi.ppd' -print -quit)
[ -n "$PPD_SRC" ] || PPD_SRC=$(find "$WORK/rpm/usr/share/cups/model/KonicaMinolta" -name '*.ppd' -print -quit)

python3 "$HERE/tools/prepare-driver.py" "$PPD_SRC" "$ROOT/cache/driver.ppd" \
    --driver-dir "$DRIVER" --filter "$DRIVER/Filters/245igdirf"

install -m 0755 "$BIN" "$ROOT/bin/km225-pappl"
chmod -R a+rX "$ROOT"

if ! id -u km225 >/dev/null 2>&1; then
    useradd --system --user-group --no-create-home \
            --home-dir "$ROOT" --shell /usr/sbin/nologin km225
fi
usermod -aG lp km225

# /usr is immutable under bootc; /etc/systemd/system is persistent and wins.
install -D -m 0644 "$HERE/systemd/km225-pappl.service" \
    /etc/systemd/system/km225-pappl.service
systemctl daemon-reload

# The vendor filter is executed from /var through a symlink; label it.
if command -v semanage >/dev/null 2>&1 && command -v restorecon >/dev/null 2>&1; then
    semanage fcontext -a -t bin_t "$DRIVER/Filters/245igdirf" 2>/dev/null || true
    semanage fcontext -a -t bin_t "$ROOT/bin/km225-pappl" 2>/dev/null || true
    restorecon -v "$DRIVER/Filters/245igdirf" "$ROOT/bin/km225-pappl" 2>/dev/null || true
fi

echo
echo "Installed under $ROOT. Add a queue, e.g.:"
echo "  sudo $ROOT/bin/km225-pappl add -n km225 -v 'usb://KONICA%20MINOLTA/206?serial=A8A6041029423&interface=1' -m km225-245igdi"
echo "  sudo systemctl enable --now km225-pappl.service"
