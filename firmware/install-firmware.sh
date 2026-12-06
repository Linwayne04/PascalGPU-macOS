#!/bin/bash
# Install the NVIDIA GP10x firmware PascalGPU needs, from YOUR linux-firmware copy,
# into /usr/local/share/pascalgpu/firmware, and build the ACR WPR image there.
# Usage: sudo firmware/install-firmware.sh <linux-firmware root>
# Every file is checked against firmware/SHA256_01.txt (size + SHA-256); any
# mismatch aborts before anything is installed.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
FW=${1:?usage: install-firmware.sh <linux-firmware root>}
DST=/usr/local/share/pascalgpu/firmware
MAN="$HERE/SHA256_01.txt"
[ "$(id -u)" = 0 ] || { echo "run with sudo" >&2; exit 1; }

while read -r size sha rel; do
  case "$rel" in ./*.bin) ;; *) continue ;; esac
  f="$FW/${rel#./}"
  [ -f "$f" ] || { echo "missing $f" >&2; exit 2; }
  got=$(/usr/bin/openssl dgst -sha256 "$f" | awk '{print $NF}')
  [ "$got" = "$sha" ] && [ "$(stat -L -f %z "$f")" = "$size" ] || { echo "mismatch $rel" >&2; exit 3; }
done < "$MAN"

TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
while read -r size sha rel; do
  case "$rel" in ./*.bin) ;; *) continue ;; esac
  mkdir -p "$TMP/nvidia/$(dirname "${rel#./nvidia/}")"
  cp -L "$FW/${rel#./}" "$TMP/${rel#./}"
done < "$MAN"
cp "$MAN" "$TMP/SHA256_01.txt"
# WPR (FECS, GPCCS, SEC2 LS images) at the address PascalPost reserves: 0xffe40000.
python3 -I "$HERE/build_wpr.py" "$TMP/nvidia" "$MAN" "$TMP" 0xffe40000 | tail -1

install -d -o root -g wheel -m 755 "$DST"
rm -rf "$DST.new"; cp -R "$TMP" "$DST.new"
chown -R root:wheel "$DST.new"; chmod -R go-w "$DST.new"
rm -rf "$DST"; mv "$DST.new" "$DST"
echo "installed $DST"
