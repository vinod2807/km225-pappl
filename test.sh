#!/usr/bin/env bash
# Offline validation: prepare the PPD from the driver ZIP, run 245igdirf on a
# duplex raster and compare against konica-native (or just check the PJL header).
# No printer is used.
set -euo pipefail

APP=$(cd "$(dirname "$0")" && pwd)
ZIP=${1:-$HOME/Downloads/BH225iGDILinux_201MU.zip}
WORK=$(mktemp -d /tmp/km225-test.XXXXXX)
trap 'rm -rf "$WORK"' EXIT

unzip -q "$ZIP" -d "$WORK"
RPM=$(find "$WORK" -path '*/For_x86_64/*.rpm' -print -quit)
mkdir -p "$WORK/rpm"
(cd "$WORK/rpm" && rpm2cpio "$RPM" | cpio -idm --quiet)
D="$WORK/rpm/usr/lib/cups/filter/KonicaMinolta/245igdi"
P=$(find "$WORK/rpm/usr/share/cups/model/KonicaMinolta" -name '225igdi.ppd' -print -quit)

python3 "$APP/tools/prepare-driver.py" "$P" "$WORK/driver.ppd" \
    --driver-dir "$D" --filter "$D/Filters/245igdirf"

# A small duplex raster from the CUPS test page.
pdfunite /usr/share/cups/data/default-testpage.pdf \
         /usr/share/cups/data/default-testpage.pdf "$WORK/two.pdf"
export PPD="$WORK/driver.ppd" CONTENT_TYPE=application/pdf FINAL_CONTENT_TYPE=application/vnd.cups-raster
OPTS='PageSize=A4 media=A4 Duplex=DuplexNoTumble sides=two-sided-long-edge Duplexer=true MediaType=Plain back-side-orientation=Normal'
/usr/lib/cups/filter/pdftopdf 1 cmp t 1 "$OPTS" "$WORK/two.pdf" > "$WORK/two.pdf2"
/usr/lib/cups/filter/pdftoraster 1 cmp t 1 "$OPTS" < "$WORK/two.pdf2" > "$WORK/in.ras"

"$D/Filters/245igdirf" 1 cmp t 1 "$OPTS" < "$WORK/in.ras" > "$WORK/vendor.prn"
bytes=$(stat -c %s "$WORK/vendor.prn")
magic=$(head -c 9 "$WORK/vendor.prn")
[ "$magic" = "$(printf '\033%%-12345X')" ] || { echo "bad PJL header" >&2; exit 1; }
echo "PASS: vendor stream $bytes bytes, valid PJL header"
echo "PPD:"
grep -E '^\*(cupsFilter|OCM_resourceDir|cupsBackSide|DefaultDuplex)' "$WORK/driver.ppd"
