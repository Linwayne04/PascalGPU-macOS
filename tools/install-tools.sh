#!/bin/bash
# Install PascalGPU's privileged helpers, the built kext and the boot-time init daemon.
# Usage: sudo tools/install-tools.sh            (after kext/PascalPost/build.sh)
# The kext's SHA-256 is recorded here; `kextdev install` refuses any other binary.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
H=/Library/PrivilegedHelperTools/PascalGPU
K="$ROOT/kext/PascalPost/out/PascalPost.kext"
[ "$(id -u)" = 0 ] || { echo "run with sudo" >&2; exit 1; }
[ -f "$K/Contents/MacOS/PascalPost" ] || { echo "build the kext first: kext/PascalPost/build.sh" >&2; exit 2; }
U=${SUDO_USER:?run through sudo from your own account}

clang -Wall -Wextra -Werror "$ROOT/userspace/pascalpostctl/pascalpostctl.c" \
  -framework IOKit -framework CoreFoundation -o "$ROOT/userspace/pascalpostctl/pascalpostctl"
install -d -o root -g wheel -m 755 "$H" /usr/local/sbin
install -o root -g wheel -m 755 "$ROOT/userspace/pascalpostctl/pascalpostctl" "$H/pascalpostctl"
install -o root -g wheel -m 755 "$ROOT/tools/deploy-efi.sh" "$H/deploy-efi"
install -o root -g wheel -m 755 "$ROOT/tools/gpu-autoinit" "$H/gpu-autoinit"
rm -rf "$H/PascalPost.kext"; cp -R "$K" "$H/PascalPost.kext"; chown -R root:wheel "$H/PascalPost.kext"
/usr/bin/openssl dgst -sha256 "$H/PascalPost.kext/Contents/MacOS/PascalPost" | awk '{print $NF}' > "$H/PascalPost.kext.sha256"
chmod 644 "$H/PascalPost.kext.sha256"

/bin/bash -n "$ROOT/tools/kextdev"
install -o root -g wheel -m 755 "$ROOT/tools/kextdev" /usr/local/sbin/kextdev
TMP=$(mktemp); printf '%s ALL=(root) NOPASSWD: /usr/local/sbin/kextdev\nDefaults!/usr/local/sbin/kextdev env_reset\n' "$U" > "$TMP"
visudo -cf "$TMP" >/dev/null && install -o root -g wheel -m 440 "$TMP" /etc/sudoers.d/kextdev; rm -f "$TMP"

install -o root -g wheel -m 644 "$ROOT/tools/org.pascalgpu.gpu-autoinit.plist" /Library/LaunchDaemons/
launchctl bootout system/org.pascalgpu.gpu-autoinit 2>/dev/null || true
launchctl bootstrap system /Library/LaunchDaemons/org.pascalgpu.gpu-autoinit.plist
echo "installed; kext sha256 $(cat "$H/PascalPost.kext.sha256")"
