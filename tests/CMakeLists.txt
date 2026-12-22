# SPDX-License-Identifier: Apache-2.0

# Tests run where the binaries run: a Windows build registers them only on a
# Windows host (win-dev, win-release); the mingw-x64 cross build only builds
# them.
if(WIN32 AND NOT CMAKE_HOST_WIN32)
    set(_psmsgr_run_tests OFF)
else()
    set(_psmsgr_run_tests ON)
endif()

if(WIN32)
    # The DLL as shipped: the PE ABI check (not of a sanitized build, which
    # imports the sanitizer runtime), and the module-definition file it was
    # linked with.
    find_program(PSMSGR_READOBJ llvm-readobj REQUIRED)
    if(NOT PSMSGR_SANITIZE)
        add_test(NAME pe_check
            COMMAND ${CMAKE_COMMAND}
                -DLIB=$<TARGET_FILE:psmsgr>
                -DMAP=${PROJECT_SOURCE_DIR}/src/libpsmsgr.map
                -DINCLUDE_DIR=${PROJECT_SOURCE_DIR}/include
                -DVERSION=${PROJECT_VERSION}
                -DREADOBJ=${PSMSGR_READOBJ}
                -P ${PROJECT_SOURCE_DIR}/cmake/CheckAbiPe.cmake)
        set_tests_properties(pe_check PROPERTIES LABELS abi)
    endif()
    add_test(NAME def_check
        COMMAND ${CMAKE_COMMAND}
            -DDEF=${PSMSGR_DEF}
            -DMAP=${PROJECT_SOURCE_DIR}/src/libpsmsgr.map
            -DVERSION=${PROJECT_VERSION}
            -P ${PROJECT_SOURCE_DIR}/cmake/CheckDef.cmake)
    set_tests_properties(def_check PROPERTIES LABELS abi)
else()
    find_package(Threads REQUIRED)
endif()

find_package(cmocka 2.0 CONFIG)
if(NOT cmocka_FOUND AND CMAKE_HOST_WIN32)
    # A Windows host has no cmocka package: the release the build container
    # uses, checked against its SHA-256, built static.
    include(FetchContent)
    FetchContent_Declare(cmocka
        URL https://cmocka.org/files/2.0/cmocka-2.0.2.tar.xz
        URL_HASH SHA256=39f92f366bdf3f1a02af4da75b4a5c52df6c9f7e736c7d65de13283f9f0ef416
        DOWNLOAD_EXTRACT_TIMESTAMP ON
        SYSTEM) # its headers, like an installed package's, are not ours to warn about
    set(BUILD_SHARED_LIBS OFF)
    set(WITH_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(UNIT_TESTING OFF CACHE BOOL "" FORCE)
    # Its include(CPack) writes a config of its own, here and not over
    # psmsgr's; and nothing of it is installed.
    set(CPACK_OUTPUT_CONFIG_FILE "${CMAKE_CURRENT_BINARY_DIR}/cmocka/CPackConfig.cmake")
    set(CPACK_SOURCE_OUTPUT_CONFIG_FILE
        "${CMAKE_CURRENT_BINARY_DIR}/cmocka/CPackSourceConfig.cmake")
    FetchContent_MakeAvailable(cmocka)
    set_property(DIRECTORY "${cmocka_SOURCE_DIR}" PROPERTY EXCLUDE_FROM_ALL TRUE)
    set(cmocka_FOUND ON)
endif()
if(NOT cmocka_FOUND)
    message(FATAL_ERROR "The tests need cmocka >= 2.0 (the build container has it). "
                        "Configure with -DPSMSGR_BUILD_TESTS=OFF to build without them.")
endif()

# cmocka catches SIGSEGV and SIGBUS to fail the test; ASan's report of the
# same crash, with its stack trace, is more useful.
set(_psmsgr_test_env "")
if(PSMSGR_SANITIZE MATCHES "address")
    list(APPEND _psmsgr_test_env "ASAN_OPTIONS=allow_user_segv_handler=0")
endif()
# On Windows a test finds psmsgr-1.dll, and the sanitizer runtime of a
# sanitized build, through PATH.
set(_psmsgr_test_path "")
if(WIN32)
    list(APPEND _psmsgr_test_path "PATH=path_list_prepend:$<TARGET_FILE_DIR:psmsgr>")
    if(PSMSGR_SANITIZE)
        get_filename_component(_psmsgr_cc_dir "${CMAKE_C_COMPILER}" DIRECTORY)
        list(APPEND _psmsgr_test_path
             "PATH=path_list_prepend:${_psmsgr_cc_dir}/../x86_64-w64-mingw32/bin")
    endif()
endif()

# cmocka test functions take a `void **state` most of them ignore. Linked
# after psmsgr_flags: with clang, the last of -Wextra and this one wins.
add_library(psmsgr_test_flags INTERFACE)
target_compile_options(psmsgr_test_flags INTERFACE -Wno-unused-parameter)

# Tests call the public API through the shared library, exactly like the
# bindings do. With STATIC they link the static library instead, which also
# gives them the internal test hooks (src/internal.h); the .so exports none.
# LABEL defaults to unit. ARGS are passed to the test program.
function(psmsgr_add_test name source)
    cmake_parse_arguments(ARG "STATIC" "LABEL" "ARGS" ${ARGN})
    if(NOT ARG_LABEL)
        set(ARG_LABEL unit)
    endif()
    add_executable(${name} ${source})
    if(ARG_STATIC)
        target_link_libraries(${name} PRIVATE psmsgr_static)
    else()
        target_link_libraries(${name} PRIVATE psmsgr)
    endif()
    target_link_libraries(${name} PRIVATE psmsgr_flags psmsgr_test_flags cmocka::cmocka)
    if(NOT WIN32)
        target_link_libraries(${name} PRIVATE Threads::Threads)
    endif()
    # layout.h: tests inspect and corrupt channel files from the outside.
    target_include_directories(${name} PRIVATE ${PROJECT_SOURCE_DIR}/src)
    target_compile_definitions(${name} PRIVATE ${_psmsgr_os_defs})
    if(NOT _psmsgr_run_tests)
        return()
    endif()
    add_test(NAME ${name} COMMAND ${name} ${ARG_ARGS})
    set_tests_properties(${name} PROPERTIES LABELS ${ARG_LABEL} TIMEOUT 300)
    if(_psmsgr_test_env)
        set_tests_properties(${name} PROPERTIES ENVIRONMENT "${_psmsgr_test_env}")
    endif()
    if(_psmsgr_test_path)
        set_tests_properties(${name} PROPERTIES ENVIRONMENT_MODIFICATION "${_psmsgr_test_path}")
    endif()
endfunction()

psmsgr_add_test(test_common test_common.c)
psmsgr_add_test(test_headers test_headers.c)
psmsgr_add_test(test_state test_state.c)
psmsgr_add_test(test_state_hooks test_state_hooks.c STATIC)

if(TARGET psmsgr-dump)
    # Under qemu-user the test itself runs emulated, and an armhf child only
    # runs through the emulator too: exec passes straight to the host kernel.
    psmsgr_add_test(test_dump test_dump.c
        ARGS ${CMAKE_CROSSCOMPILING_EMULATOR} $<TARGET_FILE:psmsgr-dump>)
    if(WIN32)
        target_link_libraries(test_dump PRIVATE shell32) # CommandLineToArgvW
    endif()
endif()

include(CheckLanguage)
check_language(CXX)
if(CMAKE_CXX_COMPILER)
    enable_language(CXX)
    add_executable(test_headers_cxx test_headers_cxx.cpp)
    target_link_libraries(test_headers_cxx PRIVATE psmsgr)
    target_compile_options(test_headers_cxx PRIVATE -Wall -Wextra -Wpedantic
                           $<$<BOOL:${PSMSGR_WERROR}>:-Werror>)
    if(_psmsgr_run_tests)
        add_test(NAME test_headers_cxx COMMAND test_headers_cxx)
        set_tests_properties(test_headers_cxx PROPERTIES LABELS unit)
        if(_psmsgr_test_path)
            set_tests_properties(test_headers_cxx PROPERTIES
                ENVIRONMENT_MODIFICATION "${_psmsgr_test_path}")
        endif()
    endif()
endif()

# Seqlock torture: select with ctest -L torture, skip with -LE torture.
psmsgr_add_test(test_torture test_torture.c STATIC LABEL torture)

# The C side of the binding tests: struct layouts and an interop writer.
add_executable(interop_helper interop_helper.c)
target_link_libraries(interop_helper PRIVATE psmsgr psmsgr_flags)
if(WIN32)
    # clock_nanosleep, static: the helper needs no DLL but psmsgr-1.dll.
    target_link_libraries(interop_helper PRIVATE -Wl,-Bstatic pthread -Wl,-Bdynamic)
endif()

# Not on Windows (spec/build-and-test.md, Windows): the waitset, which it does
# not have. Windows has its own test of notify and wait, which are named
# events there (state-channel.md §9.5).
if(WIN32)
    psmsgr_add_test(test_wait_win32 test_wait_win32.c STATIC)

    # The errno / last-error convention (c-api.md) from a caller that shares
    # the library's CRT, and from the same file built with MSVC /MT, a static
    # CRT, against psmsgr.lib: the MSVC build tools of the Windows host.
    psmsgr_add_test(test_errno_win32 test_errno_win32.c)
    if(_psmsgr_run_tests)
        set(_pf86 "ProgramFiles(x86)")
        set(_vs "")
        find_program(PSMSGR_VSWHERE vswhere
            PATHS "$ENV{${_pf86}}/Microsoft Visual Studio/Installer" NO_DEFAULT_PATH)
        if(PSMSGR_VSWHERE)
            execute_process(COMMAND "${PSMSGR_VSWHERE}" -latest -products *
                    -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64
                    -property installationPath
                OUTPUT_VARIABLE _vs OUTPUT_STRIP_TRAILING_WHITESPACE)
        endif()
        if(NOT _vs)
            message(FATAL_ERROR "The Windows tests need the MSVC build tools (Visual Studio's "
                                "\"Desktop development with C++\") for test_errno_win32_mt.")
        endif()
        set(_mt ${CMAKE_CURRENT_BINARY_DIR}/errno_mt)
        file(MAKE_DIRECTORY ${_mt})
        file(TO_NATIVE_PATH "${_vs}/VC/Auxiliary/Build/vcvars64.bat" _vcvars)
        file(TO_NATIVE_PATH "${_mt}" _mt_n)
        file(TO_NATIVE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/test_errno_win32.c" _src_n)
        file(TO_NATIVE_PATH "${PROJECT_SOURCE_DIR}/include" _inc_n)
        file(TO_NATIVE_PATH "${PROJECT_BINARY_DIR}/psmsgr.lib" _lib_n)
        file(TO_NATIVE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/build_errno_mt.cmd" _cmd_n)
        file(GLOB _psmsgr_headers ${PROJECT_SOURCE_DIR}/include/psmsgr/*.h)
        add_custom_command(OUTPUT ${_mt}/test_errno_win32_mt.exe
            COMMAND ${CMAKE_COMMAND} -E env
                "PSMSGR_VCVARS=${_vcvars}" "PSMSGR_OUT=${_mt_n}" "PSMSGR_SRC=${_src_n}"
                "PSMSGR_INCLUDE=${_inc_n}" "PSMSGR_IMPLIB=${_lib_n}"
                cmd /c "${_cmd_n}"
            DEPENDS test_errno_win32.c build_errno_mt.cmd ${_psmsgr_headers} psmsgr
                    ${PROJECT_BINARY_DIR}/psmsgr.lib
            VERBATIM)
        add_custom_target(test_errno_win32_mt ALL DEPENDS ${_mt}/test_errno_win32_mt.exe)
        add_test(NAME test_errno_win32_mt COMMAND ${_mt}/test_errno_win32_mt.exe)
        set_tests_properties(test_errno_win32_mt PROPERTIES LABELS unit TIMEOUT 300
            ENVIRONMENT "${_psmsgr_test_env}"
            ENVIRONMENT_MODIFICATION "${_psmsgr_test_path}")
    endif()
    return()
endif()

psmsgr_add_test(test_waitset test_waitset.c)

add_test(NAME abi_check
    COMMAND ${CMAKE_COMMAND}
        -DLIB=$<TARGET_FILE:psmsgr>
        -DMAP=${PROJECT_SOURCE_DIR}/src/libpsmsgr.map
        -DINCLUDE_DIR=${PROJECT_SOURCE_DIR}/include
        -DVERSION=${PROJECT_VERSION}
        -DNM=${CMAKE_NM}
        -DREADELF=${CMAKE_READELF}
        -P ${PROJECT_SOURCE_DIR}/cmake/CheckAbi.cmake)
set_tests_properties(abi_check PROPERTIES LABELS abi)

# The module-definition file of the Windows DLL, generated from the same
# version script: generated and checked here so that every build exercises
# both scripts. The Windows build checks the file it links with.
set(_psmsgr_def ${CMAKE_CURRENT_BINARY_DIR}/def_check/psmsgr.def)
add_test(NAME def_generate
    COMMAND ${CMAKE_COMMAND}
        -DMAP=${PROJECT_SOURCE_DIR}/src/libpsmsgr.map
        -DVERSION=${PROJECT_VERSION}
        -DOUT=${_psmsgr_def}
        -P ${PROJECT_SOURCE_DIR}/cmake/MapToDef.cmake)
add_test(NAME def_check
    COMMAND ${CMAKE_COMMAND}
        -DDEF=${_psmsgr_def}
        -DMAP=${PROJECT_SOURCE_DIR}/src/libpsmsgr.map
        -DVERSION=${PROJECT_VERSION}
        -P ${PROJECT_SOURCE_DIR}/cmake/CheckDef.cmake)
set_tests_properties(def_generate PROPERTIES LABELS abi FIXTURES_SETUP psmsgr_def)
set_tests_properties(def_check PROPERTIES LABELS abi FIXTURES_REQUIRED psmsgr_def)

# The checkers reject what they must (tests/abi/).
add_test(NAME abi_selftest
    COMMAND ${CMAKE_COMMAND}
        -DSOURCE_DIR=${PROJECT_SOURCE_DIR}
        -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/abi_selftest
        -DVERSION=${PROJECT_VERSION}
        -P ${PROJECT_SOURCE_DIR}/tests/abi/selftest.cmake)
set_tests_properties(abi_selftest PROPERTIES LABELS abi)
