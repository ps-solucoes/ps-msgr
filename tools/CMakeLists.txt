# SPDX-License-Identifier: Apache-2.0

# Public API through the shared library, plus layout.h for the raw view.
add_executable(psmsgr-dump psmsgr-dump.c)
target_link_libraries(psmsgr-dump PRIVATE psmsgr psmsgr_flags)
target_include_directories(psmsgr-dump PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_compile_definitions(psmsgr-dump PRIVATE ${_psmsgr_os_defs})
if(WIN32)
    # wmain: the arguments as UTF-16 (c-api.md, Tools). Control Flow Guard
    # like the DLL.
    target_compile_options(psmsgr-dump PRIVATE -municode)
    target_link_options(psmsgr-dump PRIVATE -municode -mguard=cf)
endif()
install(TARGETS psmsgr-dump RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR} COMPONENT tools)
