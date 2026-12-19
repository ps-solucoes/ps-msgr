# SPDX-License-Identifier: Apache-2.0
cmake_minimum_required(VERSION 3.25)

# Single source of truth for the version: the macros in psmsgr.h.
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/include/psmsgr/psmsgr.h" _psmsgr_version_lines
     REGEX "^#define PSMSGR_VERSION_(MAJOR|MINOR|PATCH) ")
foreach(_part MAJOR MINOR PATCH)
    string(REGEX REPLACE ".*#define PSMSGR_VERSION_${_part} ([0-9]+).*" "\\1"
           _psmsgr_${_part} "${_psmsgr_version_lines}")
endforeach()

project(psmsgr
    VERSION "${_psmsgr_MAJOR}.${_psmsgr_MINOR}.${_psmsgr_PATCH}"
    DESCRIPTION "Inter-process state exchange over shared memory"
    HOMEPAGE_URL "https://github.com/ps-solucoes/ps-msgr"
    LANGUAGES C)

include(CheckCCompilerFlag)
include(CheckLinkerFlag)
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

option(PSMSGR_BUILD_TESTS "Build the unit and torture tests" ${PROJECT_IS_TOP_LEVEL})
option(PSMSGR_BUILD_TOOLS "Build psmsgr-dump" ON)
option(PSMSGR_BUILD_BENCH "Build psmsgr-bench (shipped in the tools package)" OFF)
option(PSMSGR_BUILD_EXAMPLES "Build the C examples (examples/c; not installed)" OFF)
option(PSMSGR_WERROR "Treat compiler warnings as errors" OFF)
set(PSMSGR_SANITIZE "" CACHE STRING
    "Sanitizers to enable, as passed to -fsanitize= (e.g. address,undefined or thread)")

if(NOT CMAKE_SYSTEM_NAME MATCHES "^(Linux|Windows)$")
    message(FATAL_ERROR "ps-msgr supports Linux and Windows only")
endif()
if(WIN32 AND NOT (MINGW AND CMAKE_C_COMPILER_ID STREQUAL "Clang"))
    message(FATAL_ERROR "Windows builds use llvm-mingw (spec/build-and-test.md, Windows)")
endif()
if(CMAKE_C_BYTE_ORDER STREQUAL "BIG_ENDIAN")
    message(FATAL_ERROR "ps-msgr channel files are little-endian; big-endian targets are unsupported")
endif()
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
endif()

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
set(CMAKE_C_VISIBILITY_PRESET hidden)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# ---- flags ------------------------------------------------------------------

add_library(psmsgr_flags INTERFACE)
target_compile_options(psmsgr_flags INTERFACE
    -Wall -Wextra -Wpedantic -Wconversion -Wshadow
    -Wstrict-prototypes -Wmissing-prototypes
    $<$<BOOL:${PSMSGR_WERROR}>:-Werror>)

# Hardening, matching Debian's dpkg-buildflags. _FORTIFY_SOURCE needs
# optimization, so it is left out of Debug builds.
target_compile_options(psmsgr_flags INTERFACE
    -fstack-protector-strong
    $<$<NOT:$<CONFIG:Debug>>:-U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=3>)
if(WIN32)
    # ASLR, high-entropy ASLR and DEP are lld's defaults; Control Flow Guard
    # is not. All code is instrumented, and the DLL links with the check on
    # (below). Test programs do not: cmocka longjmps to setjmp sites built
    # without CFG, which a CFG image refuses (fail-fast).
    target_compile_options(psmsgr_flags INTERFACE -mguard=cf)
else()
    check_c_compiler_flag(-fstack-clash-protection PSMSGR_HAVE_STACK_CLASH_PROTECTION)
    if(PSMSGR_HAVE_STACK_CLASH_PROTECTION)
        target_compile_options(psmsgr_flags INTERFACE -fstack-clash-protection)
    endif()
    target_link_options(psmsgr_flags INTERFACE LINKER:-z,relro LINKER:-z,now)
endif()

if(PSMSGR_SANITIZE)
    add_compile_options(-fsanitize=${PSMSGR_SANITIZE} -fno-sanitize-recover=all
                        -fno-omit-frame-pointer)
    add_link_options(-fsanitize=${PSMSGR_SANITIZE})
endif()

# ---- library ----------------------------------------------------------------

if(WIN32)
    set(PSMSGR_SOURCES
        src/common.c
        src/os_win32.c
        src/seqcopy.c
        src/state.c
        src/waitset_win32.c)
    set(_psmsgr_os_defs _WIN32_WINNT=0x0A00 WIN32_LEAN_AND_MEAN NOMINMAX)
else()
    set(PSMSGR_SOURCES
        src/common.c
        src/os_linux.c
        src/seqcopy.c
        src/state.c
        src/waitset.c)
    set(_psmsgr_os_defs _GNU_SOURCE)
endif()

# The shared library's objects, and on Windows the static library's: there
# PSMSGR_API means dllexport while building the DLL, and a program linking
# the static library must export nothing.
function(psmsgr_objects name define)
    add_library(${name} OBJECT ${PSMSGR_SOURCES})
    target_include_directories(${name} PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)
    target_compile_definitions(${name} PRIVATE ${_psmsgr_os_defs} ${define})
    target_link_libraries(${name} PRIVATE psmsgr_flags)
endfunction()
psmsgr_objects(psmsgr_objects PSMSGR_BUILD)
if(WIN32)
    psmsgr_objects(psmsgr_static_objects PSMSGR_STATIC)
    set(_psmsgr_static_objects psmsgr_static_objects)
else()
    set(_psmsgr_static_objects psmsgr_objects)
endif()

add_library(psmsgr SHARED $<TARGET_OBJECTS:psmsgr_objects>)
add_library(psmsgr_static STATIC $<TARGET_OBJECTS:${_psmsgr_static_objects}>)
add_library(psmsgr::psmsgr ALIAS psmsgr)
add_library(psmsgr::psmsgr_static ALIAS psmsgr_static)

set(_psmsgr_map "${CMAKE_CURRENT_SOURCE_DIR}/src/libpsmsgr.map")
set_target_properties(psmsgr_static PROPERTIES OUTPUT_NAME psmsgr)
target_link_libraries(psmsgr PRIVATE psmsgr_flags)
if(WIN32)
    # psmsgr-1.dll, its import library libpsmsgr.dll.a, and psmsgr.lib for
    # MSVC; exports from a module-definition file generated from the version
    # script (c-api.md).
    set(PSMSGR_DEF "${CMAKE_CURRENT_BINARY_DIR}/psmsgr.def")
    add_custom_command(OUTPUT "${PSMSGR_DEF}"
        COMMAND ${CMAKE_COMMAND} -DMAP=${_psmsgr_map} -DVERSION=${PROJECT_VERSION}
                -DOUT=${PSMSGR_DEF} -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/MapToDef.cmake
        DEPENDS "${_psmsgr_map}" cmake/MapToDef.cmake cmake/PsmsgrAbi.cmake
        VERBATIM)
    target_sources(psmsgr PRIVATE "${PSMSGR_DEF}")
    set_target_properties(psmsgr PROPERTIES
        OUTPUT_NAME psmsgr-${PROJECT_VERSION_MAJOR}
        PREFIX ""
        ARCHIVE_OUTPUT_NAME psmsgr)
    add_custom_command(TARGET psmsgr POST_BUILD
        COMMAND ${CMAKE_DLLTOOL} -m i386:x86-64 -d ${PSMSGR_DEF}
                -D psmsgr-${PROJECT_VERSION_MAJOR}.dll -l ${CMAKE_CURRENT_BINARY_DIR}/psmsgr.lib
        BYPRODUCTS "${CMAKE_CURRENT_BINARY_DIR}/psmsgr.lib"
        VERBATIM)

    # QueryUnbiasedInterruptTimePrecise is in api-ms-win-core-realtime-l1-1-1,
    # which KERNEL32 does not forward and mingw has no import library for
    # (state-channel.md §9.6). The static library carries the import itself.
    set(_psmsgr_realtime "${CMAKE_CURRENT_BINARY_DIR}/libpsmsgr_realtime.a")
    add_custom_command(OUTPUT "${_psmsgr_realtime}"
        COMMAND ${CMAKE_DLLTOOL} -m i386:x86-64
                -d ${CMAKE_CURRENT_SOURCE_DIR}/src/realtime.def -l ${_psmsgr_realtime}
        DEPENDS src/realtime.def
        VERBATIM)
    add_custom_target(psmsgr_realtime_lib DEPENDS "${_psmsgr_realtime}")
    add_dependencies(psmsgr psmsgr_realtime_lib)
    add_dependencies(psmsgr_static psmsgr_realtime_lib)
    target_link_libraries(psmsgr PRIVATE "${_psmsgr_realtime}" bcrypt ntdll)
    target_link_options(psmsgr PRIVATE -mguard=cf)
    # The merge runs when the archive is rebuilt; this makes a new import
    # archive rebuild it.
    set_source_files_properties(src/os_win32.c PROPERTIES OBJECT_DEPENDS "${_psmsgr_realtime}")
    add_custom_command(TARGET psmsgr_static POST_BUILD
        COMMAND ${CMAKE_AR} qL $<TARGET_FILE:psmsgr_static> ${_psmsgr_realtime}
        VERBATIM)
    target_link_libraries(psmsgr_static INTERFACE bcrypt ntdll)
else()
    set_target_properties(psmsgr PROPERTIES
        VERSION ${PROJECT_VERSION}
        SOVERSION ${PROJECT_VERSION_MAJOR}
        LINK_DEPENDS "${_psmsgr_map}")
    target_link_options(psmsgr PRIVATE LINKER:--version-script=${_psmsgr_map})
    # Fails the link when the map lists a symbol that is not defined (binutils 2.40).
    check_linker_flag(C "LINKER:--no-undefined-version" PSMSGR_HAVE_NO_UNDEFINED_VERSION)
    if(PSMSGR_HAVE_NO_UNDEFINED_VERSION)
        target_link_options(psmsgr PRIVATE LINKER:--no-undefined-version)
    endif()
    # Sanitizer runtimes leave undefined symbols in shared objects (clang).
    if(NOT PSMSGR_SANITIZE)
        target_link_options(psmsgr PRIVATE LINKER:--no-undefined)
    endif()
endif()

# On Windows, the headers declare the functions dllimport unless told the
# library is static.
target_compile_definitions(psmsgr_static INTERFACE PSMSGR_STATIC)

foreach(_target psmsgr psmsgr_static)
    target_include_directories(${_target} PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
endforeach()

# ---- install / package ------------------------------------------------------

install(TARGETS psmsgr EXPORT psmsgrTargets
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
        COMPONENT runtime NAMELINK_COMPONENT dev
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR} COMPONENT runtime  # the DLL
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR} COMPONENT dev)     # its import library
if(WIN32)
    install(FILES "${CMAKE_CURRENT_BINARY_DIR}/psmsgr.lib"
        DESTINATION ${CMAKE_INSTALL_LIBDIR} COMPONENT dev)
endif()
install(TARGETS psmsgr_static EXPORT psmsgrTargets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR} COMPONENT dev)
install(DIRECTORY include/psmsgr DESTINATION ${CMAKE_INSTALL_INCLUDEDIR} COMPONENT dev)

install(EXPORT psmsgrTargets NAMESPACE psmsgr::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/psmsgr COMPONENT dev)
configure_package_config_file(cmake/psmsgrConfig.cmake.in
    "${CMAKE_CURRENT_BINARY_DIR}/psmsgrConfig.cmake"
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/psmsgr)
write_basic_package_version_file("${CMAKE_CURRENT_BINARY_DIR}/psmsgrConfigVersion.cmake"
    COMPATIBILITY SameMajorVersion)
install(FILES
    "${CMAKE_CURRENT_BINARY_DIR}/psmsgrConfig.cmake"
    "${CMAKE_CURRENT_BINARY_DIR}/psmsgrConfigVersion.cmake"
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/psmsgr COMPONENT dev)

# Relocatable: prefix is derived from the .pc file's own location.
file(RELATIVE_PATH PSMSGR_PC_PREFIX_REL "${CMAKE_INSTALL_FULL_LIBDIR}/pkgconfig"
     "${CMAKE_INSTALL_PREFIX}")
string(REGEX REPLACE "/$" "" PSMSGR_PC_PREFIX_REL "${PSMSGR_PC_PREFIX_REL}")
# What the static library needs on top (pkg-config --static).
set(PSMSGR_PC_LIBS_PRIVATE "")
if(WIN32)
    set(PSMSGR_PC_LIBS_PRIVATE " -lbcrypt -lntdll")
endif()
configure_file(cmake/psmsgr.pc.in "${CMAKE_CURRENT_BINARY_DIR}/psmsgr.pc" @ONLY)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/psmsgr.pc"
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig COMPONENT dev)

if(PSMSGR_BUILD_TOOLS)
    add_subdirectory(tools)
endif()
if(PSMSGR_BUILD_BENCH)
    add_subdirectory(bench)
endif()
if(PSMSGR_BUILD_EXAMPLES)
    add_subdirectory(examples/c)
endif()

set(CPACK_PACKAGE_NAME psmsgr)
set(CPACK_PACKAGE_VENDOR "PS Soluções")
set(CPACK_PACKAGE_CONTACT "ps-msgr maintainers")
set(CPACK_GENERATOR DEB)
set(CPACK_STRIP_FILES ON)
set(CPACK_DEB_COMPONENT_INSTALL ON)
set(CPACK_COMPONENTS_ALL runtime dev)
if(PSMSGR_BUILD_TOOLS OR PSMSGR_BUILD_BENCH)
    list(APPEND CPACK_COMPONENTS_ALL tools)
endif()
set(CPACK_DEBIAN_FILE_NAME DEB-DEFAULT)
set(CPACK_DEBIAN_PACKAGE_SHLIBDEPS ON)
set(CPACK_DEBIAN_PACKAGE_GENERATE_SHLIBS ON)
set(CPACK_DEBIAN_PACKAGE_GENERATE_SHLIBS_POLICY ">=")
set(CPACK_DEBIAN_ENABLE_COMPONENT_DEPENDS ON)
set(CPACK_DEBIAN_RUNTIME_PACKAGE_NAME libpsmsgr${PROJECT_VERSION_MAJOR})
set(CPACK_DEBIAN_RUNTIME_PACKAGE_SECTION libs)
set(CPACK_DEBIAN_DEV_PACKAGE_NAME libpsmsgr-dev)
set(CPACK_DEBIAN_DEV_PACKAGE_SECTION libdevel)
set(CPACK_COMPONENT_DEV_DEPENDS runtime)
set(CPACK_DEBIAN_TOOLS_PACKAGE_NAME psmsgr-tools)
set(CPACK_DEBIAN_TOOLS_PACKAGE_SECTION utils)
set(CPACK_COMPONENT_TOOLS_DEPENDS runtime)
# Lets dpkg-shlibdeps find the not yet installed libpsmsgr.so.1 that the
# tools link; the dependency on it is the component dependency above.
set(CPACK_DEBIAN_PACKAGE_SHLIBDEPS_PRIVATE_DIRS "${CMAKE_CURRENT_BINARY_DIR}")
if(WIN32)
    # The Windows zip (build-and-test.md, Windows): every component in one
    # archive, its paths at the top, the copyright file once. The post-build
    # script checks the zip as it ships.
    set(CPACK_GENERATOR ZIP)
    set(CPACK_PACKAGE_FILE_NAME psmsgr-${PROJECT_VERSION}-win-x64)
    set(CPACK_INCLUDE_TOPLEVEL_DIRECTORY OFF)
    install(FILES cmake/debian-copyright RENAME copyright DESTINATION . COMPONENT runtime)
    set(CPACK_POST_BUILD_SCRIPTS "${CMAKE_CURRENT_SOURCE_DIR}/cmake/CheckWinZip.cmake")
    set(CPACK_PSMSGR_CMAKE "${CMAKE_COMMAND}")
    set(CPACK_PSMSGR_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
    set(CPACK_PSMSGR_MAP "${_psmsgr_map}")
    set(CPACK_PSMSGR_VERSION "${PROJECT_VERSION}")
    set(CPACK_PSMSGR_BUILD_TYPE "${CMAKE_BUILD_TYPE}")
    set(CPACK_PSMSGR_READOBJ "${PSMSGR_READOBJ}")
    # A zip entry's time is local time with no zone, which PowerShell's
    # Expand-Archive reads as the user's local time: packed at UTC, it is up
    # to 12 hours ahead west of UTC, and a build that uses the files sees them
    # newer than its own outputs. The entries carry the day before the
    # commit's time, in the past in every zone.
    execute_process(COMMAND git log -1 --format=%ct
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        OUTPUT_VARIABLE _psmsgr_commit_time OUTPUT_STRIP_TRAILING_WHITESPACE
        RESULT_VARIABLE _psmsgr_git_rc ERROR_QUIET)
    if(_psmsgr_git_rc EQUAL 0 AND _psmsgr_commit_time MATCHES "^[0-9]+$")
        math(EXPR CPACK_PSMSGR_EPOCH "${_psmsgr_commit_time} - 86400")
    endif()
    set(CPACK_PROJECT_CONFIG_FILE "${CMAKE_CURRENT_SOURCE_DIR}/cmake/CPackWinZip.cmake")
else()
    foreach(comp IN LISTS CPACK_COMPONENTS_ALL)
        string(TOUPPER ${comp} COMP)
        install(FILES cmake/debian-copyright RENAME copyright
            DESTINATION ${CMAKE_INSTALL_DATADIR}/doc/${CPACK_DEBIAN_${COMP}_PACKAGE_NAME}
            COMPONENT ${comp})
    endforeach()
endif()
include(CPack)

# ---- tests ------------------------------------------------------------------

if(PSMSGR_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
