# SPDX-License-Identifier: Apache-2.0
#
# CPack post-build script of the Windows zip (spec/build-and-test.md,
# Windows, Release zip): the zip is psmsgr-<version>-win-x64.zip, it holds
# exactly the files the spec lists, and its DLL, stripped as it ships, passes
# the PE ABI check (CheckAbiPe.cmake). A failure fails cpack.
# CPack passes the CPACK_PSMSGR_* variables from CMakeLists.txt.

cmake_minimum_required(VERSION 3.25)

set(_name psmsgr-${CPACK_PSMSGR_VERSION}-win-x64.zip)
list(LENGTH CPACK_PACKAGE_FILES _n)
get_filename_component(_got_name "${CPACK_PACKAGE_FILES}" NAME)
if(NOT _n EQUAL 1 OR NOT _got_name STREQUAL _name)
    message(FATAL_ERROR "CheckWinZip: expected ${_name}, got ${CPACK_PACKAGE_FILES}")
endif()

set(_dir "${CPACK_TOPLEVEL_DIRECTORY}/zip-check")
file(REMOVE_RECURSE "${_dir}")
file(ARCHIVE_EXTRACT INPUT "${CPACK_PACKAGE_FILES}" DESTINATION "${_dir}")
file(GLOB_RECURSE _got LIST_DIRECTORIES false RELATIVE "${_dir}" "${_dir}/*")
list(SORT _got)

string(REGEX MATCH "^[0-9]+" _major "${CPACK_PSMSGR_VERSION}")
string(TOLOWER "${CPACK_PSMSGR_BUILD_TYPE}" _config)
file(GLOB _headers RELATIVE "${CPACK_PSMSGR_SOURCE_DIR}"
     "${CPACK_PSMSGR_SOURCE_DIR}/include/psmsgr/*.h")
set(_want
    bin/psmsgr-${_major}.dll
    bin/psmsgr-dump.exe
    copyright
    ${_headers}
    lib/cmake/psmsgr/psmsgrConfig.cmake
    lib/cmake/psmsgr/psmsgrConfigVersion.cmake
    lib/cmake/psmsgr/psmsgrTargets.cmake
    lib/cmake/psmsgr/psmsgrTargets-${_config}.cmake
    lib/libpsmsgr.a
    lib/libpsmsgr.dll.a
    lib/pkgconfig/psmsgr.pc
    lib/psmsgr.lib)
list(SORT _want)
if(NOT _got STREQUAL _want)
    string(REPLACE ";" "\n  " _got_s "${_got}")
    string(REPLACE ";" "\n  " _want_s "${_want}")
    message(FATAL_ERROR "CheckWinZip: ${_name} holds\n  ${_got_s}\nexpected\n  ${_want_s}")
endif()

execute_process(
    COMMAND "${CPACK_PSMSGR_CMAKE}"
        "-DLIB=${_dir}/bin/psmsgr-${_major}.dll"
        "-DMAP=${CPACK_PSMSGR_MAP}"
        "-DINCLUDE_DIR=${CPACK_PSMSGR_SOURCE_DIR}/include"
        "-DVERSION=${CPACK_PSMSGR_VERSION}"
        "-DREADOBJ=${CPACK_PSMSGR_READOBJ}"
        -P "${CPACK_PSMSGR_SOURCE_DIR}/cmake/CheckAbiPe.cmake"
    RESULT_VARIABLE _rc)
if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "CheckWinZip: the PE ABI check failed on the DLL in ${_name}")
endif()
list(LENGTH _got _count)
message(STATUS "CheckWinZip: ${_name}: ${_count} files, PE ABI check passed")
