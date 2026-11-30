# Windows build on Linux (no MSYS2)

The CTR NF VR builds of `sacredfire.exe` are cross-compiled on Linux with
[llvm-mingw](https://github.com/mstorsjo/llvm-mingw) (UCRT + libc++, the same ABI as MSYS2 CLANG64,
which the OCTR releases use).

```bash
DLLDIR=<OCTR v0.8.8 bin folder> bash tools/vr/xbuild/setup-deps.sh /home/user/xbuild
BB_VERSION=v0.8.8 bash tools/vr/xbuild/build.sh /home/user/xbuild   # out/win/sacredfire.exe
```

- Libraries that OCTR ships as DLLs (SDL3, FFmpeg, xxHash, Vulkan loader, libc++) are linked
  through import libraries made from the shipped DLLs themselves, with headers of the same
  versions (SDL 3.4.18, FFmpeg n9.0.2 = libavcodec 63.1.102, xxHash 0.8.3). The exe therefore runs
  with the DLLs already in OCTR's `bin\` and replaces only `sacredfire.exe`.
- Static libraries (fmt, liblzma, Zydis, miniz, sirit, FSR) are built from source.
- Check against the release: `llvm-readobj --coff-imports` of the cloud build and of OCTR
  v0.8.8's `sacredfire.exe` list the same DLLs and functions, except two C runtime startup
  functions (`IsProcessorFeaturePresent`, `_fpreset`) from the newer mingw-w64 runtime.
