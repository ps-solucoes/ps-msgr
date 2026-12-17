# SPDX-License-Identifier: Apache-2.0
#
# ctest script: the ABI checkers reject what they must.
#   - a declaration inside a comment is not a declaration
#   - CheckDef.cmake fails on a module-definition file that lacks an export
#     of the version script, and ignores symbols named in its comments
#   - CheckAbiPe.cmake, on canned llvm-readobj output, passes a DLL that
#     imports only from KERNEL32, and fails closed: on no imports at all, an
#     import without a name, and a DLL not on the allowlist
#
# cmake -DSOURCE_DIR=<source dir> -DWORK_DIR=<dir> -DVERSION=<x.y.z> -P selftest.cmake

cmake_minimum_required(VERSION 3.25)

set(_errors "")
include("${SOURCE_DIR}/cmake/PsmsgrAbi.cmake")

psmsgr_read_declared("${SOURCE_DIR}/tests/abi/commented" _declared)
if(NOT _declared STREQUAL "psmsgr_live")
    string(APPEND _errors "  commented declarations counted: \"${_declared}\"\n")
endif()

set(_map "${SOURCE_DIR}/src/libpsmsgr.map")
set(_def "${WORK_DIR}/psmsgr.def")
execute_process(COMMAND "${CMAKE_COMMAND}" -DMAP=${_map} -DVERSION=${VERSION} -DOUT=${_def}
                        -P "${SOURCE_DIR}/cmake/MapToDef.cmake"
    COMMAND_ERROR_IS_FATAL ANY)
file(READ "${_def}" _text)
string(REPLACE "    psmsgr_version\n" "" _text "${_text}")
file(WRITE "${WORK_DIR}/missing.def" "${_text}")
execute_process(COMMAND "${CMAKE_COMMAND}" -DDEF=${WORK_DIR}/missing.def -DMAP=${_map}
                        -DVERSION=${VERSION} -P "${SOURCE_DIR}/cmake/CheckDef.cmake"
    RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _out)
if(_rc EQUAL 0 OR NOT _out MATCHES "exports differ")
    string(APPEND _errors "  CheckDef accepted a .def without psmsgr_version:\n${_out}\n")
endif()

# A symbol named in a comment of the version script is not an export.
file(READ "${_map}" _text)
file(WRITE "${WORK_DIR}/commented.map" "/* psmsgr_ghost; */\n# psmsgr_spirit;\n${_text}")
execute_process(COMMAND "${CMAKE_COMMAND}" -DDEF=${_def} -DMAP=${WORK_DIR}/commented.map
                        -DVERSION=${VERSION} -P "${SOURCE_DIR}/cmake/CheckDef.cmake"
    RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _out)
if(NOT _rc EQUAL 0)
    string(APPEND _errors "  CheckDef counted symbols in comments:\n${_out}\n")
endif()

# llvm-readobj --coff-exports --coff-imports, abridged.
psmsgr_read_map("${_map}" "${VERSION}" _syms _versioned _nodes _map_errors)
set(_exports "")
set(_ordinal 1)
foreach(_sym IN LISTS _syms)
    string(APPEND _exports "Export {\n  Ordinal: ${_ordinal}\n  Name: ${_sym}\n  RVA: 0x1000\n}\n")
    math(EXPR _ordinal "${_ordinal} + 1")
endforeach()
function(_import name out)
    set(${out} "Import {\n  Name: ${name}\n  ImportLookupTableRVA: 0x2000\n  ImportAddressTableRVA: 0x3000\n  Symbol: X (0)\n}\n" PARENT_SCOPE)
endfunction()
_import(KERNEL32.dll _kernel32)
_import(api-ms-win-crt-runtime-l1-1-0.dll _crt)
_import(USER32.dll _user32)
set(_nameless "Import {\n  ImportLookupTableRVA: 0x2000\n}\n")
#        case       dump                              expected
set(_cases
    "good|${_exports}${_kernel32}${_crt}|"
    "none|${_exports}|no imports found"
    "nameless|${_exports}${_kernel32}${_nameless}|import without a DLL name"
    "user32|${_exports}${_kernel32}${_user32}|not on the allowlist: USER32.dll")
foreach(_case IN LISTS _cases)
    string(REPLACE "|" ";" _fields "${_case}")
    list(GET _fields 0 _name)
    list(GET _fields 1 _dump)
    list(GET _fields 2 _expect)
    file(WRITE "${WORK_DIR}/${_name}.txt" "${_dump}")
    execute_process(COMMAND "${CMAKE_COMMAND}" -DLIB=psmsgr-1.dll -DMAP=${_map}
                            -DINCLUDE_DIR=${SOURCE_DIR}/include -DVERSION=${VERSION}
                            -DDUMP=${WORK_DIR}/${_name}.txt -P "${SOURCE_DIR}/cmake/CheckAbiPe.cmake"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _out)
    if(_expect STREQUAL "")
        if(NOT _rc EQUAL 0)
            string(APPEND _errors "  CheckAbiPe rejected the ${_name} DLL:\n${_out}\n")
        endif()
    elseif(_rc EQUAL 0 OR NOT _out MATCHES "${_expect}")
        string(APPEND _errors "  CheckAbiPe did not report \"${_expect}\" (${_name}):\n${_out}\n")
    endif()
endforeach()

if(_errors)
    message(FATAL_ERROR "ABI checker self-test failed:\n${_errors}")
endif()
message(STATUS "ABI checker self-test passed")
