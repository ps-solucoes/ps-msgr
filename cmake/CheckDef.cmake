# SPDX-License-Identifier: Apache-2.0
#
# ctest script: checks a module-definition file, the one the DLL and its
# import libraries are built from, on its own terms: a LIBRARY
# psmsgr-<major>.dll line, then EXPORTS listing exactly the names that end in
# ";" in the version script's global sections, sorted, once each. A name
# missing here still leaves the DLL exporting it (dllexport), but the import
# libraries made from this file lack it.
#
# cmake -DDEF=<psmsgr.def> -DMAP=<libpsmsgr.map> -DVERSION=<x.y.z> -P CheckDef.cmake

cmake_minimum_required(VERSION 3.25)

foreach(_var DEF MAP VERSION)
    if(NOT ${_var})
        message(FATAL_ERROR "CheckDef: ${_var} not set")
    endif()
endforeach()

file(READ "${DEF}" _def)
set(_errors "")
string(REGEX MATCH "^([0-9]+)" _major "${VERSION}")
if(NOT _def MATCHES "\nLIBRARY psmsgr-${_major}\\.dll\nEXPORTS\n")
    string(APPEND _errors "  no \"LIBRARY psmsgr-${_major}.dll\" followed by EXPORTS\n")
endif()
string(REGEX REPLACE ".*\nEXPORTS\n" "" _exports "${_def}")
string(REGEX MATCHALL "[^\n]+" _lines "${_exports}")
set(_def_syms "")
foreach(_line IN LISTS _lines)
    if(NOT _line MATCHES "^    (psmsgr_[a-z0-9_]+)$")
        string(APPEND _errors "  not an export line: \"${_line}\"\n")
    else()
        list(APPEND _def_syms "${CMAKE_MATCH_1}")
    endif()
endforeach()

# Independently of PsmsgrAbi.cmake: every "psmsgr_name;" in the script
# outside comments and local: sections.
file(READ "${MAP}" _map)
string(REGEX REPLACE "/\\*([^*]|\\*+[^*/])*\\*+/" "" _map "${_map}")
string(REGEX REPLACE "#[^\n]*" "" _map "${_map}")
string(REGEX REPLACE "local:[^}]*" "" _map "${_map}")
string(REPLACE ";" "," _map "${_map}") # ";" separates CMake list elements
string(REGEX MATCHALL "psmsgr_[a-z0-9_]+[ \t]*," _map_entries "${_map}")
set(_map_syms "")
foreach(_entry IN LISTS _map_entries)
    string(REGEX MATCH "psmsgr_[a-z0-9_]+" _sym "${_entry}")
    list(APPEND _map_syms "${_sym}")
endforeach()
list(SORT _map_syms)
if(NOT _def_syms STREQUAL _map_syms)
    string(APPEND _errors "  exports differ from ${MAP}:\n    def: ${_def_syms}\n    map: ${_map_syms}\n")
endif()

if(_errors)
    message(FATAL_ERROR "def check failed for ${DEF}:\n${_errors}")
endif()
list(LENGTH _def_syms _count)
message(STATUS "def check passed for ${DEF} (${_count} exports)")
