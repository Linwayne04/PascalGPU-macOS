#!/bin/bash
# Install the Vulkan stack system-wide (LunarG SDK layout) so any Vulkan app finds the GTX 1050:
#   /usr/local/lib/libvulkan.1.dylib          Khronos Vulkan-Loader
#   /usr/local/lib/libvulkan_nouveau.dylib    NVK (Mesa with mesa/patches)
#   /usr/local/share/vulkan/icd.d/nouveau_icd.json
# Usage: sudo tools/install-vulkan.sh <libvulkan_nouveau.dylib> <libvulkan.1.x.y.dylib>
#        sudo tools/install-vulkan.sh --uninstall
set -euo pipefail
P=/usr/local
[ "$(id -u)" = 0 ] || { echo "run with sudo" >&2; exit 1; }
if [ "${1:-}" = "--uninstall" ]; then
  rm -f "$P/lib/libvulkan_nouveau.dylib" "$P/share/vulkan/icd.d/nouveau_icd.json"
  echo "removed NVK (loader left in place)"; exit 0
fi
NVK=${1:?libvulkan_nouveau.dylib}; LOADER=${2:?libvulkan.1.x.y.dylib}
install -d -o root -g wheel -m 755 "$P/lib" "$P/share/vulkan/icd.d"
install -o root -g wheel -m 755 "$NVK" "$P/lib/libvulkan_nouveau.dylib"
L=$(basename "$LOADER")
install -o root -g wheel -m 755 "$LOADER" "$P/lib/$L"
ln -sf "$L" "$P/lib/libvulkan.1.dylib"; ln -sf libvulkan.1.dylib "$P/lib/libvulkan.dylib"
cat > "$P/share/vulkan/icd.d/nouveau_icd.json" <<JSON
{
    "file_format_version": "1.0.1",
    "ICD": { "library_path": "$P/lib/libvulkan_nouveau.dylib", "api_version": "1.3.318", "library_arch": "64" }
}
JSON
chmod 644 "$P/share/vulkan/icd.d/nouveau_icd.json"
shasum -a 256 "$P/lib/libvulkan_nouveau.dylib" "$P/lib/$L"
