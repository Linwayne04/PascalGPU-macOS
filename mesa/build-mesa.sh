#!/bin/bash
# Build NVK for macOS: Mesa 25.2.8 + mesa/patches.
# Usage: mesa/build-mesa.sh <mesa-25.2.8 source dir> <build dir>
# Needs: meson, ninja, python3 (mako, packaging, pyyaml), Rust + bindgen (NAK),
#        LLVM 19 + clang + SPIRV-LLVM-Translator + libclc 19 (for mesa_clc) on PATH / PKG_CONFIG_PATH,
#        libdrm 2.4.123 headers (LIBDRM_INC, headers only; no DRM on macOS).
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
SRC=${1:?mesa source}; B=${2:?build dir}
: "${LIBDRM_INC:?set LIBDRM_INC to the libdrm-2.4.123 source dir}"
if [ ! -e "$SRC/.pascalgpu-patched" ]; then
  (cd "$SRC" && git init -q 2>/dev/null; git add -A >/dev/null; git -c user.name=build -c user.email=build@localhost commit -qm base >/dev/null || true
   git -c user.name=build -c user.email=build@localhost am -q "$HERE"/patches/*.patch) && touch "$SRC/.pascalgpu-patched"
fi
export CC=/usr/bin/cc CXX=/usr/bin/c++ OBJC=/usr/bin/cc
export BINDGEN_EXTRA_CLANG_ARGS="-I$LIBDRM_INC -I$LIBDRM_INC/include/drm"
meson setup "$B" "$SRC" -Dbuildtype=debugoptimized \
  -Dvulkan-drivers=nouveau -Dgallium-drivers= -Dplatforms=macos \
  -Degl=disabled -Dglx=disabled -Dglvnd=disabled -Dgles1=disabled -Dgles2=disabled -Dopengl=false \
  -Dllvm=enabled -Dshared-llvm=disabled -Dmesa-clc=enabled -Dcpp_rtti=false \
  "-Dc_args=-I$LIBDRM_INC" "-Dcpp_args=-isystem $LIBDRM_INC" \
  -Dvulkan-layers= -Dtools= -Dbuild-tests=false \
  -Dexpat=disabled -Dzstd=disabled -Dlibunwind=disabled -Dlmsensors=disabled -Dvalgrind=disabled \
  -Dxlib-lease=disabled -Dgallium-rusticl=false
ninja -C "$B" src/nouveau/vulkan/libvulkan_nouveau.dylib
echo "built $B/src/nouveau/vulkan/libvulkan_nouveau.dylib"
