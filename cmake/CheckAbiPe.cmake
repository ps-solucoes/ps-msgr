# SPDX-License-Identifier: Apache-2.0
#
# ctest script: checks the Windows DLL's ABI surface (spec/build-and-test.md,
# Windows), the PE counterpart of CheckAbi.cmake.
#   - the DLL is psmsgr-<major>.dll
#   - it exports exactly the symbols of the version script, and the
#     PSMSGR_API declarations in the public headers are exactly those
#   - it imports only from KERNEL32, ADVAPI32, bcrypt, ntdll,
#     api-ms-win-core-realtime-l1-1-1 and the UCRT's api-ms-win-crt-*: no
#     libgcc, libwinpthread, libunwind or libc++, so it needs nothing
#     installed on a supported Windows
#
# cmake -DLIB=<psmsgr-1.dll> -DMAP=<libpsmsgr.map> -DINCLUDE_DIR=<include>
#       -DVERSION=<x.y.z> -DREADOBJ=<llvm-readobj> -P CheckAbiPe.cmake
# With -DDUMP=<file> in place of READOBJ, the llvm-readobj output is read from
# the file (tests/abi/selftest.cmake).

cmake_minimum_required(VERSION 3.25)

foreach(_var LIB MAP INCLUDE_DIR VERSION)
    if(NOT ${_var})
        message(FATAL_ERROR "CheckAbiPe: ${_var} not set")
    endif()
endforeach()

if(DUMP)
    file(READ "${DUMP}" _dump)
elseif(READOBJ)
    execute_process(COMMAND "${READOBJ}" --coff-exports --coff-imports "${LIB}"
        OUTPUT_VARIABLE _dump COMMAND_ERROR_IS_FATAL ANY)
else()
    message(FATAL_ERROR "CheckAbiPe: READOBJ not set")
endif()

include("${CMAKE_CURRENT_LIST_DIR}/PsmsgrAbi.cmake")
string(REGEX MATCH "^([0-9]+)" _major "${VERSION}")
psmsgr_read_map("${MAP}" "${VERSION}" _map_syms _versioned _nodes _errors)

get_filename_component(_file "${LIB}" NAME)
if(NOT _file STREQUAL "psmsgr-${_major}.dll")
    string(APPEND _errors "  DLL is not psmsgr-${_major}.dll: ${_file}\n")
endif()

# "Export {\n  Ordinal: N\n  Name: sym\n  RVA: ...\n}"
string(REGEX MATCHALL "Export {[^}]*}" _export_blocks "${_dump}")
set(_exported "")
foreach(_block IN LISTS _export_blocks)
    if(_block MATCHES "Name: ([^\n]+)")
        string(STRIP "${CMAKE_MATCH_1}" _sym)
        list(APPEND _exported "${_sym}")
        if(NOT _sym IN_LIST _map_syms)
            string(APPEND _errors "  exported but not in ${MAP}: ${_sym}\n")
        endif()
    else()
        string(APPEND _errors "  export without a name (by ordinal only)\n")
    endif()
endforeach()
foreach(_sym IN LISTS _map_syms)
    if(NOT _sym IN_LIST _exported)
        string(APPEND _errors "  in ${MAP} but not exported: ${_sym}\n")
    endif()
endforeach()

psmsgr_read_declared("${INCLUDE_DIR}" _declared)
foreach(_sym IN LISTS _declared)
    if(NOT _sym IN_LIST _map_syms)
        string(APPEND _errors "  declared PSMSGR_API but not in ${MAP}: ${_sym}\n")
    endif()
endforeach()
foreach(_sym IN LISTS _map_syms)
    if(NOT _sym IN_LIST _declared)
        string(APPEND _errors "  in ${MAP} but not declared PSMSGR_API: ${_sym}\n")
    endif()
endforeach()

# "Import {\n  Name: KERNEL32.dll\n ..." and the delay-load "DelayImport {".
# Fails closed: every DLL imports at least KERNEL32, so no import block at
# all means the output was not understood.
string(REGEX MATCHALL "Import {[^}]*}" _import_blocks "${_dump}")
if(NOT _import_blocks)
    string(APPEND _errors "  no imports found: llvm-readobj output not understood\n")
endif()
set(_allowed "^(kernel32|advapi32|bcrypt|ntdll|api-ms-win-core-realtime-l1-1-1|api-ms-win-crt-[a-z0-9-]+)\\.dll$")
foreach(_block IN LISTS _import_blocks)
    if(_block MATCHES "Name: ([^\n]+)")
        string(STRIP "${CMAKE_MATCH_1}" _dll)
        string(TOLOWER "${_dll}" _lower)
        if(NOT _lower MATCHES "${_allowed}")
            string(APPEND _errors "  imports from a DLL not on the allowlist: ${_dll}\n")
        endif()
    else()
        string(APPEND _errors "  import without a DLL name\n")
    endif()
endforeach()

if(_errors)
    message(FATAL_ERROR "PE ABI check failed for ${LIB}:\n${_errors}")
endif()
list(LENGTH _exported _count)
message(STATUS "PE ABI check passed for ${LIB} (${_count} symbols)")
