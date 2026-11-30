#!/usr/bin/env bash
# CTR NF VR: build the Windows sacredfire.exe on Linux (llvm-mingw), like build.sh's MSYS2 branch.
# Usage: bash tools/vr/xbuild/build.sh [WORKDIR]   (run setup-deps.sh first)
# Output: out/win/sacredfire.exe, out/win/openxr_loader.dll, out/win/VERSION
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../../.." && pwd)
W=${1:-/home/user/xbuild}
cd "$ROOT"
release=${BB_VERSION:-$(python3 tools/build_version.py)}
export BB_VERSION=$release
# The VR build id in the VR log: VR_BUILD (e.g. v0.9.6-cloud.3) and the commit, "+dirty" with local changes.
commit=$(git rev-parse --short HEAD)$(git diff --quiet HEAD -- src gpu/shim gpu/shadps4 gpu/CMakeLists.txt || echo +dirty)
vr_build="${VR_BUILD:-$release-local} ($commit)"
git submodule update --init --recursive
for patch in gpu/patches/fsr-vulkan/*.patch; do
    if ! git -C gpu/third_party/fsr-vulkan apply --reverse --check "$PWD/$patch" 2>/dev/null; then
        git -C gpu/third_party/fsr-vulkan apply "$PWD/$patch"
    fi
done
export PKG_CONFIG_LIBDIR=$W/prefix/lib/pkgconfig PKG_CONFIG_PATH=
export PATH=$W/host/bin:$PATH
cmake -S gpu -B out/gpu-xwin -G Ninja -DCMAKE_TOOLCHAIN_FILE="$HERE/toolchain-llvm-mingw.cmake" \
    -DLLVM_MINGW="$W/llvm-mingw" -DBB_XPREFIX="$W/prefix" -DCMAKE_PREFIX_PATH="$W/prefix" \
    -DCMAKE_BUILD_TYPE=RelWithDebInfo -DBB_PGO=off -DSACREDFIRE_RELEASE="$release" -DBB_LTO="${BB_LTO:-OFF}" -DVR_BUILD_ID="$vr_build"
ninja -C out/gpu-xwin sacredfire ${BB_TARGETS:-}
mkdir -p out/win
# As packaging/windows/make_portable.py: the shipped exe goes without debug information; the
# unstripped one stays in out/gpu-xwin for crash addresses.
"$W/llvm-mingw/bin/llvm-strip" --strip-debug -o out/win/sacredfire.exe out/gpu-xwin/sacredfire.exe
# CTR NF VR: the OpenXR loader goes beside the exe (setup-deps.sh builds it).
cp "$W/prefix-openxr/bin/libopenxr_loader.dll" out/win/openxr_loader.dll
printf '%s-windows\n' "$release" > out/win/VERSION
echo "Built $ROOT/out/win/sacredfire.exe ($(cat out/win/VERSION))"
