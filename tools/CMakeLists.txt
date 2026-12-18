# SPDX-License-Identifier: Apache-2.0

# Public API through the shared library, plus layout.h for the raw view.
add_executable(psmsgr-dump psmsgr-dump.c)
# On Windows the static library: the tool opens the data file by the path the
# library resolves (psmi_paths_init), which the DLL does not export.
if(WIN32)
    target_link_libraries(psmsgr-dump PRIVATE psmsgr_static psmsgr_flags)
else()
    target_link_libraries(psmsgr-dump PRIVATE psmsgr psmsgr_flags)
endif()
target_include_directories(psmsgr-dump PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_compile_definitions(psmsgr-dump PRIVATE ${_psmsgr_os_defs})
if(WIN32)
    # wmain: the arguments as UTF-16 (c-api.md, Tools). Control Flow Guard
    # like the DLL.
    target_compile_options(psmsgr-dump PRIVATE -municode)
    target_link_options(psmsgr-dump PRIVATE -municode -mguard=cf)
endif()
install(TARGETS psmsgr-dump RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR} COMPONENT tools)
