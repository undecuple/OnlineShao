# Windows x64 cross build on Linux with llvm-mingw (clang, lld, libc++, UCRT), used by tools/release_local.py.
#   cmake -S . -B build/x -G Ninja -DCMAKE_TOOLCHAIN_FILE=tools/release/llvm-mingw.cmake -DLLVM_MINGW_ROOT=DIR
# Build-time tools (xbe_recomp) run through CMAKE_CROSSCOMPILING_EMULATOR, which release_local.py points at
# tools/release/host_tool.sh and a Linux build of the same tools.
set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_PROCESSOR x86_64)

if(NOT LLVM_MINGW_ROOT AND DEFINED ENV{LLVM_MINGW_ROOT})
    set(LLVM_MINGW_ROOT "$ENV{LLVM_MINGW_ROOT}")
endif()
set(LLVM_MINGW_ROOT "${LLVM_MINGW_ROOT}" CACHE PATH "llvm-mingw folder (holds bin/)")
list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES LLVM_MINGW_ROOT)

set(_bin "${LLVM_MINGW_ROOT}/bin")
set(CMAKE_C_COMPILER "${_bin}/x86_64-w64-mingw32-clang")
set(CMAKE_CXX_COMPILER "${_bin}/x86_64-w64-mingw32-clang++")
set(CMAKE_RC_COMPILER "${_bin}/x86_64-w64-mingw32-windres")
set(CMAKE_AR "${_bin}/llvm-ar" CACHE FILEPATH "archiver")
set(CMAKE_RANLIB "${_bin}/llvm-ranlib" CACHE FILEPATH "ranlib")

set(CMAKE_FIND_ROOT_PATH "${LLVM_MINGW_ROOT}/x86_64-w64-mingw32")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)

# llvm-mingw defaults to the Windows 7 API level; the game targets Windows 10.
set(CMAKE_C_FLAGS_INIT "-D_WIN32_WINNT=0x0A00")
set(CMAKE_CXX_FLAGS_INIT "-D_WIN32_WINNT=0x0A00")
# One self-contained executable: libc++, libunwind, compiler-rt and winpthreads are linked in.
set(CMAKE_EXE_LINKER_FLAGS_INIT "-static")
