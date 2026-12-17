# SPDX-License-Identifier: Apache-2.0
#
# ctest script: the ABI checkers reject what they must.
#   - a declaration inside a comment is not a declaration
#   - CheckDef.cmake fails, naming the symbol, on a module-definition file
#     that lacks an export of the version script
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

if(_errors)
    message(FATAL_ERROR "ABI checker self-test failed:\n${_errors}")
endif()
message(STATUS "ABI checker self-test passed")
