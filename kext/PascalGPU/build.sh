#!/bin/bash
# Build PascalGPU.kext (0.43, multi-client native Vulkan transport; formerly PascalPost).
# Usage: kext/PascalGPU/build.sh <linux-firmware root>
#   The linux-firmware checkout provides NVIDIA's GP10x firmware; nothing from
#   it is stored in this repository. Every file is SHA-256 checked first.
# Output: kext/PascalGPU/out/PascalGPU.kext
set -euo pipefail
SRC=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$SRC/../.." && pwd)
FW=${1:?usage: build.sh <linux-firmware root>}
OUT="$SRC/out"; NAME=PascalGPU
MAN="$ROOT/firmware/SHA256_01.txt"
mkdir -p "$OUT"

SDK=$(xcrun --show-sdk-path)
KHDR="$SDK/System/Library/Frameworks/Kernel.framework/Headers"
[ -d "$KHDR" ] || { echo "Kernel.framework headers missing in $KHDR" >&2; exit 1; }
CFLAGS=( -arch x86_64 -fapple-kext -mkernel -nostdinc -I"$KHDR"
  -DKERNEL -DKERNEL_PRIVATE -DDRIVER_PRIVATE -DAPPLE -DNeXT
  -mmacosx-version-min=15.0 -g0
  -std=c++17 -fno-rtti -fno-exceptions -fno-builtin -fno-common
  -Wall -Wno-unused-parameter -Wno-inconsistent-missing-override -O2 )

# VPR scrubber (linux-firmware nvidia/gp102/nvdec/scrubber.bin) is embedded in the kext.
SCRUB="$FW/nvidia/gp102/nvdec/scrubber.bin"
WANT=$(awk '$3=="./nvidia/gp102/nvdec/scrubber.bin"{print $2}' "$MAN")
GOT=$(/usr/bin/openssl dgst -sha256 "$SCRUB" | awk '{print $NF}')
[ -n "$WANT" ] && [ "$WANT" = "$GOT" ] || { echo "scrubber.bin SHA-256 mismatch" >&2; exit 4; }
python3 -I - "$SCRUB" "$OUT/fw_scrubber_01.h" "$GOT" <<'PY'
import sys
b = open(sys.argv[1], 'rb').read()
with open(sys.argv[2], 'w') as f:
    f.write('// generated from linux-firmware nvidia/gp102/nvdec/scrubber.bin (sha256 %s)\n' % sys.argv[3])
    f.write('// NVIDIA firmware, LICENCE.nvidia (linux-firmware): do not redistribute\n')
    f.write('static const uint32_t kFwScrubberLen = %d;\n' % len(b))
    f.write('static const uint8_t kFwScrubber[%d] = {\n' % len(b))
    for i in range(0, len(b), 16):
        f.write('  ' + ', '.join('0x%02x' % x for x in b[i:i+16]) + ',\n')
    f.write('};\n')
PY

# Known-firmware table (name, size, SHA-256) used to admit uploads from user space.
python3 -I - "$MAN" "$OUT/fw_table_01.h" <<'PY'
import sys
rows = []
for line in open(sys.argv[1]):
    p = line.split()
    if len(p) == 3 and p[2].endswith('.bin'):
        rows.append((p[2][2:], int(p[0]), p[1]))
assert 0 < len(rows) <= 32, len(rows)
with open(sys.argv[2], 'w') as f:
    f.write('// generated from firmware/SHA256_01.txt\n')
    f.write('struct FwEntry { const char *name; uint32_t size; uint8_t sha[32]; };\n')
    f.write('static const uint32_t kFwCount = %d;\n' % len(rows))
    f.write('static const FwEntry kFwTable[%d] = {\n' % len(rows))
    for n, sz, h in rows:
        f.write('  { "%s", %d, { %s } },\n' % (n, sz, ', '.join('0x' + h[i:i+2] for i in range(0, 64, 2))))
    f.write('};\n')
PY

# GR software init tables (sw_nonctx/sw_ctx/sw_bundle_init/sw_method_init).
python3 -I "$SRC/gen/gen_gr_sw.py" "$FW" "$OUT/gr_sw_01.h"
cp "$SRC"/gen/*.h "$OUT/"

xcrun clang++ "${CFLAGS[@]}" -I"$OUT" -I"$SRC" -c "$SRC/${NAME}.cpp" -o "$OUT/$NAME.o"
K="$OUT/$NAME.kext"
rm -rf "$K"; mkdir -p "$K/Contents/MacOS"
xcrun clang++ -arch x86_64 -mmacosx-version-min=15.0 -fapple-kext -nostdlib \
  -Xlinker -kext -lkmodc++ -lkmod -lcc_kext "$OUT/$NAME.o" -o "$K/Contents/MacOS/$NAME"
cp "$SRC/Info.plist" "$K/Contents/Info.plist"
plutil -lint "$K/Contents/Info.plist" >/dev/null
[ "$(nm "$K/Contents/MacOS/$NAME" | grep -c _kmod_info)" -ge 1 ]
echo "built $K"
echo "sha256 $(/usr/bin/openssl dgst -sha256 "$K/Contents/MacOS/$NAME" | awk '{print $NF}')"
