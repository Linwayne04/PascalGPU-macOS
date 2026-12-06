#!/bin/bash
# Stage PascalPost.kext into the OpenCore EFI of the boot disk for the next boot.
# Fail-closed: the kext binary must match the SHA-256 recorded by install-tools.sh.
# Backs up config.plist and any previous PascalPost.kext under /var/db/pascalgpu-efi-backups.
set -eu
H=/Library/PrivilegedHelperTools/PascalGPU
K="$H/PascalPost.kext"; BIN="$K/Contents/MacOS/PascalPost"
EXPECT=$(/bin/cat "$H/PascalPost.kext.sha256")
[ -f "$BIN" ] || { echo missing-kext >&2; exit 2; }
HASH=$(/usr/bin/openssl dgst -sha256 "$BIN" | /usr/bin/awk '{print $NF}')
[ -n "$EXPECT" ] && [ "$HASH" = "$EXPECT" ] || { echo kext-hash-mismatch >&2; exit 3; }

# EFI partition of the disk holding the booted APFS container (never hard-code diskNs1).
STORE=$(/usr/sbin/diskutil info -plist / | /usr/bin/plutil -extract APFSPhysicalStores.0.APFSPhysicalStore raw -) || { echo no-boot-store >&2; exit 4; }
WHOLE=$(/usr/sbin/diskutil info -plist "$STORE" | /usr/bin/plutil -extract ParentWholeDisk raw -) || { echo no-boot-disk >&2; exit 4; }
DEV=$(/usr/sbin/diskutil list -plist "$WHOLE" | /usr/bin/python3 -c 'import plistlib,sys; d=plistlib.loads(sys.stdin.buffer.read()); e=[p["DeviceIdentifier"] for x in d["AllDisksAndPartitions"] for p in x.get("Partitions",[]) if p.get("Content")=="EFI"]; print(e[0] if len(e)==1 else "")')
[ -n "$DEV" ] || { echo no-efi-partition >&2; exit 4; }
EFI=/tmp/pascalgpu-efi; /bin/mkdir -p "$EFI"
/usr/sbin/diskutil unmount "/dev/$DEV" >/dev/null 2>&1 || true
/sbin/mount | /usr/bin/grep -Fq " on $EFI " || /sbin/mount_msdos "/dev/$DEV" "$EFI"
CFG="$EFI/EFI/OC/config.plist"; [ -f "$CFG" ] || { echo missing-config >&2; exit 6; }
BACK=/var/db/pascalgpu-efi-backups/$(/bin/date +%Y%m%dT%H%M%S)
/bin/mkdir -p "$BACK"; /bin/chmod 700 /var/db/pascalgpu-efi-backups
/bin/cp -p "$CFG" "$BACK/config.plist.before"
/usr/bin/python3 - "$CFG" <<'PY'
import plistlib, sys
p = sys.argv[1]
with open(p, 'rb') as f: d = plistlib.load(f)
add = d.setdefault('Kernel', {}).setdefault('Add', [])
entry = {'Arch': 'x86_64', 'BundlePath': 'PascalPost.kext', 'Comment': 'PascalGPU 0.42 (GTX 1050 Vulkan; kext PascalPost)',
         'Enabled': True, 'ExecutablePath': 'Contents/MacOS/PascalPost', 'MaxKernel': '', 'MinKernel': '',
         'PlistPath': 'Contents/Info.plist'}
add[:] = [x for x in add if x.get('BundlePath') != 'PascalPost.kext'] + [entry]
with open(p, 'wb') as f: plistlib.dump(d, f, fmt=plistlib.FMT_XML, sort_keys=False)
PY
/usr/bin/plutil -lint "$CFG" >/dev/null
[ -d "$EFI/EFI/OC/Kexts/PascalPost.kext" ] && /bin/mv "$EFI/EFI/OC/Kexts/PascalPost.kext" "$BACK/PascalPost.kext.previous" || true
/bin/cp -pR "$K" "$EFI/EFI/OC/Kexts/PascalPost.kext"; /bin/sync
echo "staged for next boot; backup in $BACK"
