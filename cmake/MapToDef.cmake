# SPDX-License-Identifier: Apache-2.0
#
# Generates the module-definition file of the Windows DLL from the version
# script: PE has no symbol versions, so the export list is the ABI there
# (spec/c-api.md). The DLL is psmsgr-<major>.dll.
#
# cmake -DMAP=<libpsmsgr.map> -DVERSION=<x.y.z> -DOUT=<psmsgr.def> -P MapToDef.cmake

cmake_minimum_required(VERSION 3.25)

foreach(_var MAP VERSION OUT)
    if(NOT ${_var})
        message(FATAL_ERROR "MapToDef: ${_var} not set")
    endif()
endforeach()

include("${CMAKE_CURRENT_LIST_DIR}/PsmsgrAbi.cmake")
psmsgr_read_map("${MAP}" "${VERSION}" _syms _versioned _nodes _errors)
if(_errors)
    message(FATAL_ERROR "MapToDef: ${MAP} is invalid:\n${_errors}")
endif()
string(REGEX MATCH "^([0-9]+)" _major "${VERSION}")

set(_def "; Generated from src/libpsmsgr.map by cmake/MapToDef.cmake. Do not edit.\n")
string(APPEND _def "LIBRARY psmsgr-${_major}.dll\nEXPORTS\n")
list(SORT _syms)
foreach(_sym IN LISTS _syms)
    string(APPEND _def "    ${_sym}\n")
endforeach()
# Rewrite only on change, so that the DLL relinks only when the ABI changes.
file(CONFIGURE OUTPUT "${OUT}" CONTENT "${_def}")
