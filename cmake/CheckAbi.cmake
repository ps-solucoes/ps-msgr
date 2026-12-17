# SPDX-License-Identifier: Apache-2.0
#
# ctest script: checks the shared library's ABI surface.
#   - the exported symbols, with their version nodes, are exactly the ones
#     listed in the version script, and the PSMSGR_API declarations in the
#     public headers are exactly those symbols
#   - version nodes are PSMSGR_<major>[.<minor>], the minor is at most the
#     library's, and the SONAME is libpsmsgr.so.<major>
#   - no libatomic: no __atomic_* references and no libatomic in NEEDED.
#     Either would mean a non-lock-free (e.g. 64-bit) atomic slipped in,
#     which on ARMv7 is a library call instead of an ldrex/strex loop.
#
# cmake -DLIB=<libpsmsgr.so> -DMAP=<libpsmsgr.map> -DINCLUDE_DIR=<include>
#       -DVERSION=<x.y.z> -DNM=<nm> -DREADELF=<readelf> -P CheckAbi.cmake

cmake_minimum_required(VERSION 3.25)

foreach(_var LIB MAP INCLUDE_DIR VERSION NM READELF)
    if(NOT ${_var})
        message(FATAL_ERROR "CheckAbi: ${_var} not set")
    endif()
endforeach()

execute_process(COMMAND "${NM}" -D --defined-only "${LIB}"
    OUTPUT_VARIABLE _defined COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${NM}" -D --undefined-only "${LIB}"
    OUTPUT_VARIABLE _undefined COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${READELF}" -d "${LIB}"
    OUTPUT_VARIABLE _dynamic COMMAND_ERROR_IS_FATAL ANY)

include("${CMAKE_CURRENT_LIST_DIR}/PsmsgrAbi.cmake")
string(REGEX MATCH "^([0-9]+)" _major "${VERSION}")
psmsgr_read_map("${MAP}" "${VERSION}" _map_syms _expected _node_names _errors)

# "<addr> <type> <name>[@@version]"; a version node is defined as an A symbol.
set(_exported "")
string(REPLACE "\n" ";" _defined "${_defined}")
foreach(_line IN LISTS _defined)
    if(_line MATCHES "^[0-9a-fA-F]+ ([A-Za-z]) ([^ ]+)$")
        set(_sym "${CMAKE_MATCH_2}")
        if(CMAKE_MATCH_1 STREQUAL "A" AND _sym IN_LIST _node_names)
            continue()
        endif()
        list(APPEND _exported "${_sym}")
        if(NOT _sym IN_LIST _expected)
            string(APPEND _errors "  exported but not in ${MAP}: ${_sym}\n")
        endif()
    endif()
endforeach()
foreach(_sym IN LISTS _expected)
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

if(NOT _dynamic MATCHES "Library soname: \\[libpsmsgr\\.so\\.${_major}\\]")
    string(REGEX MATCH "Library soname: \\[[^]]*\\]" _soname "${_dynamic}")
    string(APPEND _errors "  SONAME is not libpsmsgr.so.${_major}: ${_soname}\n")
endif()
if(_undefined MATCHES "__atomic_")
    string(APPEND _errors "  references __atomic_* (libatomic call)\n")
endif()
if(_dynamic MATCHES "libatomic")
    string(APPEND _errors "  links libatomic\n")
endif()

if(_errors)
    message(FATAL_ERROR "ABI check failed for ${LIB}:\n${_errors}")
endif()
list(LENGTH _expected _count)
message(STATUS "ABI check passed for ${LIB} (${_count} symbols)")
