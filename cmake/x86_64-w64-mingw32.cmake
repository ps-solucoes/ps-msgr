# SPDX-License-Identifier: Apache-2.0
#
# Cross toolchain for Windows x64 (spec/build-and-test.md, Windows): the
# pinned llvm-mingw release in the build container, at /opt/llvm-mingw.
# Set LLVM_MINGW to use another install of the same release.

set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_PROCESSOR x86_64)

if(DEFINED ENV{LLVM_MINGW})
    file(TO_CMAKE_PATH "$ENV{LLVM_MINGW}" _llvm_mingw) # C:\... on a Windows host
else()
    set(_llvm_mingw /opt/llvm-mingw)
endif()

if(CMAKE_HOST_WIN32)
    set(_exe .exe)
else()
    set(_exe "")
endif()

set(CMAKE_C_COMPILER   ${_llvm_mingw}/bin/x86_64-w64-mingw32-clang${_exe})
set(CMAKE_CXX_COMPILER ${_llvm_mingw}/bin/x86_64-w64-mingw32-clang++${_exe})   # header test only
set(CMAKE_RC_COMPILER  ${_llvm_mingw}/bin/x86_64-w64-mingw32-windres${_exe})
set(CMAKE_DLLTOOL      ${_llvm_mingw}/bin/llvm-dlltool${_exe})
set(PSMSGR_READOBJ     ${_llvm_mingw}/bin/llvm-readobj${_exe} CACHE FILEPATH "llvm-readobj")
set(CMAKE_AR           ${_llvm_mingw}/bin/llvm-ar${_exe} CACHE FILEPATH "llvm-ar")
set(CMAKE_STRIP        ${_llvm_mingw}/bin/llvm-strip${_exe} CACHE FILEPATH "llvm-strip") # CPack

set(CMAKE_FIND_ROOT_PATH ${_llvm_mingw}/x86_64-w64-mingw32)
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
