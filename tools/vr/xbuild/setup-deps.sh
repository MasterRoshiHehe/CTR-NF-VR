#!/usr/bin/env bash
# CTR NF VR: Windows cross-build toolchain and dependencies on Linux (no MSYS2 needed).
# Usage: bash tools/vr/xbuild/setup-deps.sh [WORKDIR]   (default /home/user/xbuild)
# Produces WORKDIR/llvm-mingw (compiler), WORKDIR/host/bin/glslang (shader compiler, Linux),
# WORKDIR/prefix (Windows headers, static libs, import libraries, pkg-config files).
# DLL-backed libraries (SDL3, Opus, xxHash, Vulkan loader; FFmpeg only if DLLDIR has it, as up to
# OCTR v0.9.5) link against import libraries made from the player's own OCTR DLLs (DLLDIR, from v0.9.6), with
# headers of the same versions, so the exe matches the DLLs that ship with OCTR.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
W=${1:-/home/user/xbuild}
DLLDIR=${DLLDIR:-/mnt/user-data/uploads/CTRNFVR/OCTR-VR/bin}
LLVM_MINGW=20261117
GLSLANG=16.6.0 VKH=v1.4.369 VMA=v3.5.0 FMT=12.2.1 ROBIN=v1.4.1 XXHASH=v0.8.3 XZ=v5.8.4
SDL=release-3.4.18 FFMPEG=n9.0.2 BOOST=1.92.0 OPUS=${OPUS:-v1.6.1} OPENXR=release-1.1.65
mkdir -p "$W/src" "$W/prefix/include" "$W/prefix/lib/pkgconfig" "$W/host"
cd "$W"
TC=$W/llvm-mingw-$LLVM_MINGW-ucrt-ubuntu-22.04-x86_64
if [[ ! -x $TC/bin/x86_64-w64-mingw32-clang ]]; then
    curl -sfL -o llvm-mingw.tar.xz https://github.com/mstorsjo/llvm-mingw/releases/download/$LLVM_MINGW/llvm-mingw-$LLVM_MINGW-ucrt-ubuntu-22.04-x86_64.tar.xz
    tar xf llvm-mingw.tar.xz && rm llvm-mingw.tar.xz
fi
ln -sfn "$TC" "$W/llvm-mingw"
P=$W/prefix
clone() { [[ -d src/$1 && $(git -C "src/$1" describe --tags 2>/dev/null) == "$3" ]] || { rm -rf "src/$1"; git clone -q --depth 1 -b "$3" "https://github.com/$2" "src/$1"; }; }
clone glslang KhronosGroup/glslang $GLSLANG
clone vkh KhronosGroup/Vulkan-Headers $VKH
clone vma GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator $VMA
clone fmt fmtlib/fmt $FMT
clone robin Tessil/robin-map $ROBIN
clone xxhash Cyan4973/xxHash $XXHASH
clone xz tukaani-project/xz $XZ
clone sdl libsdl-org/SDL $SDL
clone opus xiph/opus $OPUS
clone openxr KhronosGroup/OpenXR-SDK $OPENXR
if [[ -f $DLLDIR/avcodec-63.dll && ! -d src/ffmpeg ]]; then
    git clone -q --depth 1 --filter=blob:none --sparse -b $FFMPEG https://github.com/FFmpeg/FFmpeg src/ffmpeg
    git -C src/ffmpeg sparse-checkout set libavcodec libavutil libavformat libswscale libswresample >/dev/null
fi
if [[ ! -d src/boost ]]; then
    curl -sfL -o boost.tar.xz https://github.com/boostorg/boost/releases/download/boost-$BOOST/boost-$BOOST-b2-nodocs.tar.xz
    mkdir -p src/boost && tar xf boost.tar.xz -C src/boost --strip-components=1 && rm boost.tar.xz
fi
# Host glslang (Linux), for the shaders compiled at build time.
if [[ ! -x host/bin/glslang ]]; then
    (cd src/glslang && python3 update_glslang_sources.py >/dev/null 2>&1 || true)
    cmake -S src/glslang -B build/glslang -G Ninja -DCMAKE_BUILD_TYPE=Release -DENABLE_OPT=OFF \
        -DGLSLANG_TESTS=OFF -DBUILD_TESTING=OFF -DCMAKE_INSTALL_PREFIX="$W/host" >/dev/null
    ninja -C build/glslang install >/dev/null
fi
TOOLCHAIN=$HERE/toolchain-llvm-mingw.cmake
xcmake() { local s=$1 b=$2; shift 2; cmake -S "$s" -B "$b" -G Ninja -DCMAKE_TOOLCHAIN_FILE="$TOOLCHAIN" \
    -DLLVM_MINGW="$W/llvm-mingw" -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$P" "$@" >/dev/null && ninja -C "$b" install >/dev/null; }
# Header-only and static libraries.
[[ -f $P/include/vulkan/vulkan.hpp ]] || xcmake src/vkh build/vkh
[[ -f $P/include/vk_mem_alloc.h ]] || cp src/vma/include/vk_mem_alloc.h "$P/include/"
[[ -f $P/lib/libfmt.a ]] || xcmake src/fmt build/fmt -DFMT_TEST=OFF -DFMT_DOC=OFF
[[ -d $P/share/cmake/tsl-robin-map ]] || xcmake src/robin build/robin
[[ -d $P/include/boost ]] || cp -r src/boost/boost "$P/include/"
[[ -f $P/lib/liblzma.a ]] || xcmake src/xz build/xz -DBUILD_SHARED_LIBS=OFF -DXZ_NLS=OFF -DXZ_DOC=OFF \
    -DXZ_TOOL_XZ=OFF -DXZ_TOOL_XZDEC=OFF -DXZ_TOOL_LZMADEC=OFF -DXZ_TOOL_LZMAINFO=OFF -DXZ_TOOL_SCRIPTS=OFF
# DLL-backed libraries: headers of the shipped version + import library from the shipped DLL.
implib() { # dll libname [libdir] [dll name in the import table]
    # Exports that live outside executable sections (e.g. libc++'s locale::id statics) are marked
    # DATA: without it the linker binds a direct data reference to a jump thunk instead of
    # auto-importing it, and the exe reads the thunk's bytes as the variable (cloud.1 crashed in
    # static init: use_facet found no codecvt, filebuf threw bad_cast).
    local dll=$DLLDIR/$1 def=$W/build/$2.def out=${3:-$P/lib}
    mkdir -p "$W/build" "$out"
    { echo "LIBRARY ${4:-$1}"; echo EXPORTS
      python3 - "$W/llvm-mingw/bin/llvm-readobj" "$dll" <<'PY'
import re, subprocess, sys
readobj, dll = sys.argv[1:3]
sections = subprocess.run([readobj, '--sections', dll], capture_output=True, text=True, check=True).stdout
code = []   # [start, end) of executable sections
for block in sections.split('Section {')[1:]:
    va = int(re.search(r'VirtualAddress: (0x[0-9A-Fa-f]+)', block).group(1), 16)
    size = int(re.search(r'VirtualSize: (0x[0-9A-Fa-f]+)', block).group(1), 16)
    if 'IMAGE_SCN_MEM_EXECUTE' in block:
        code.append((va, va + size))
exports = subprocess.run([readobj, '--coff-exports', dll], capture_output=True, text=True, check=True).stdout
for block in exports.split('Export {')[1:]:
    name = re.search(r'Name: (\S*)', block)
    rva = re.search(r'RVA: (0x[0-9A-Fa-f]+)', block)
    if not name or not name.group(1) or not rva:
        continue
    r = int(rva.group(1), 16)
    print(name.group(1) + ('' if any(a <= r < b for a, b in code) else ' DATA'))
PY
    } > "$def"
    "$W/llvm-mingw/bin/llvm-dlltool" -m i386:x86-64 -d "$def" -l "$out/lib$2.dll.a"
}
pc() { # name version libs cflags
    printf 'prefix=%s\nName: %s\nDescription: %s\nVersion: %s\nLibs: -L${prefix}/lib %s\nCflags: -I${prefix}/include %s\n' \
        "$P" "$1" "$1" "$2" "$3" "${4:-}" > "$P/lib/pkgconfig/$1.pc"; }
implib vulkan-1.dll vulkan-1
# The C++ runtime: OCTR ships MSYS2's libc++.dll, which has libunwind built in (_Unwind_Resume is
# imported from libc++.dll, not libunwind.dll). Linking against an import library of that DLL
# (lib-msys, searched before llvm-mingw's own) gives the same imports as the OCTR release.
implib libc++.dll c++ "$P/lib-msys"
implib sdl3.dll SDL3 "$P/lib" SDL3.dll; cp -r src/sdl/include/SDL3 "$P/include/"; pc sdl3 3.4.18 "-lSDL3 -mwindows"   # MSYS2 SDL3 adds -mwindows: the exe is a GUI-subsystem program, as OCTR ships it
implib libxxhash.dll xxhash; cp src/xxhash/xxhash.h "$P/include/"; pc libxxhash 0.8.3 -lxxhash
# Opus (voice chat, OCTR v0.9.6+): libopus-0.dll beside the exe.
if [[ -f $DLLDIR/libopus-0.dll ]]; then
    implib libopus-0.dll opus; mkdir -p "$P/include/opus"; cp src/opus/include/*.h "$P/include/opus/"
    pc opus "${OPUS#v}" -lopus "-I\${prefix}/include/opus"
fi
if [[ -f $DLLDIR/avcodec-63.dll ]]; then
    for l in avcodec:avcodec-63 avformat:avformat-63 avutil:avutil-61 swscale:swscale-10 swresample:swresample-7; do
        name=${l%%:*}; implib "${l#*:}.dll" "$name"; mkdir -p "$P/include/lib$name"
        (cd src/ffmpeg/lib$name && find . -name '*.h' -exec cp --parents {} "$P/include/lib$name/" \;)
        pc "lib$name" 9.0.2 "-l$name"
    done
    # FFmpeg's configure-generated public header.
    cat > "$P/include/libavutil/avconfig.h" <<'H'
/* Generated by ffmpeg configure */
#ifndef AVUTIL_AVCONFIG_H
#define AVUTIL_AVCONFIG_H
#define AV_HAVE_BIGENDIAN 0
#define AV_HAVE_FAST_UNALIGNED 1
#endif /* AVUTIL_AVCONFIG_H */
H
    echo '#define FFMPEG_VERSION "n9.0.2"' > "$P/include/libavutil/ffversion.h"
fi
# CTR NF VR: the OpenXR loader (openxr_loader.dll beside the exe, loaded at run time; the headers
# are in gpu/third_party/openxr). Built here: OCTR does not ship one. lld has no --version-script,
# so MinGW takes the exports from the loader's .def (patch); -static: no libc++ DLL of its own.
git -C src/openxr apply --reverse --check "$HERE/openxr-loader-mingw.patch" 2>/dev/null ||
    git -C src/openxr apply "$HERE/openxr-loader-mingw.patch"
if [[ ! -f $W/prefix-openxr/bin/libopenxr_loader.dll ]]; then
    cmake -S src/openxr -B build/openxr -G Ninja -DCMAKE_TOOLCHAIN_FILE="$TOOLCHAIN" \
        -DLLVM_MINGW="$W/llvm-mingw" -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$W/prefix-openxr" \
        -DDYNAMIC_LOADER=ON -DBUILD_TESTS=OFF -DBUILD_API_LAYERS=OFF -DCMAKE_SHARED_LINKER_FLAGS=-static >/dev/null
    ninja -C build/openxr install >/dev/null
fi
echo "Toolchain and dependencies ready in $W"
