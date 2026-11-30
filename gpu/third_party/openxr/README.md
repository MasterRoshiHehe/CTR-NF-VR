# OpenXR headers

`include/openxr/openxr.h`, `openxr_platform.h` and `openxr_platform_defines.h` from the
Khronos OpenXR-SDK, tag `release-1.1.65`, unchanged. Licence: Apache-2.0 OR MIT (both texts here).

CTR NF VR (`gpu/shim/bbport_vr.cpp`) uses them with `XR_NO_PROTOTYPES` and loads
`openxr_loader.dll` at run time. `tools/vr/xbuild/setup-deps.sh` builds that loader from the same tag.
