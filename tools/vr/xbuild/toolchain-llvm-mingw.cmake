# CMake toolchain: Windows x86-64 (UCRT, libc++) with llvm-mingw, the same ABI as MSYS2 CLANG64.
set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_PROCESSOR x86_64)
if(NOT LLVM_MINGW)
    set(LLVM_MINGW $ENV{LLVM_MINGW})
endif()
set(CMAKE_C_COMPILER ${LLVM_MINGW}/bin/x86_64-w64-mingw32-clang)
set(CMAKE_CXX_COMPILER ${LLVM_MINGW}/bin/x86_64-w64-mingw32-clang++)
set(CMAKE_RC_COMPILER ${LLVM_MINGW}/bin/x86_64-w64-mingw32-windres)
set(CMAKE_AR ${LLVM_MINGW}/bin/llvm-ar)
set(CMAKE_RANLIB ${LLVM_MINGW}/bin/llvm-ranlib)
set(CMAKE_FIND_ROOT_PATH ${LLVM_MINGW}/x86_64-w64-mingw32 ${CMAKE_INSTALL_PREFIX} ${BB_XPREFIX})
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
# MSYS2's mingw-w64 targets Windows 10 by default (llvm-mingw: Windows 7); the port uses
# Windows 10 1809+ APIs (CreateFileMapping2, MapViewOfFile3). Same minimum as the OCTR release.
# include-ci: the port's mixed-case Windows header names (Windows.h, Shlobj.h) on a
# case-sensitive file system.
set(_bb_flags "-D_WIN32_WINNT=0x0A00 -DNTDDI_VERSION=0x0A00000C -isystem ${CMAKE_CURRENT_LIST_DIR}/include-ci")
set(CMAKE_C_FLAGS_INIT "${_bb_flags}")
set(CMAKE_CXX_FLAGS_INIT "${_bb_flags}")
# Link against the C++ runtime OCTR ships (setup-deps.sh: lib-msys), not llvm-mingw's.
if(BB_XPREFIX)
    set(CMAKE_EXE_LINKER_FLAGS_INIT "-L${BB_XPREFIX}/lib-msys")
    set(CMAKE_SHARED_LINKER_FLAGS_INIT "-L${BB_XPREFIX}/lib-msys")
endif()
