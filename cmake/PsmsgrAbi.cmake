# SPDX-License-Identifier: Apache-2.0
#
# The ABI as the sources define it, shared by the ABI checks and the
# module-definition file generator:
#   psmsgr_read_map(<map> <version> <syms> <versioned> <nodes> <errors>)
#     the exported symbols of the version script, the same as sym@@NODE, the
#     node names, and the rule violations found in the script itself: node
#     names PSMSGR_<major>[.<minor>] matching the version, a parent on every
#     node but the base one, no wildcards, no symbol listed twice
#   psmsgr_read_declared(<include_dir> <syms>)
#     the functions the public headers declare PSMSGR_API

function(psmsgr_read_map map version out_syms out_versioned out_nodes out_errors)
    set(_errors "")
    string(REGEX MATCH "^([0-9]+)\\.([0-9]+)" _ "${version}")
    set(_major "${CMAKE_MATCH_1}")
    set(_minor "${CMAKE_MATCH_2}")

    # "NODE { global: sym; ... local: *; } [PARENT];"
    file(READ "${map}" _map)
    string(REGEX REPLACE "/\\*([^*]|\\*+[^*/])*\\*+/" "" _map "${_map}")
    string(REGEX REPLACE "#[^\n]*" "" _map "${_map}")
    # ";" separates CMake list elements.
    string(REPLACE ";" "," _map "${_map}")
    string(REGEX MATCHALL "[A-Za-z0-9_.]+[ \t\r\n]*{[^}]*}[^,]*," _nodes "${_map}")
    if(NOT _nodes)
        string(APPEND _errors "  no version node in ${map}\n")
    endif()
    set(_node_names "")
    set(_versioned "")
    set(_syms "")
    foreach(_node IN LISTS _nodes)
        string(REGEX MATCH "^([A-Za-z0-9_.]+)[ \t\r\n]*{([^}]*)}[ \t\r\n]*([A-Za-z0-9_.]*)"
               _ "${_node}")
        set(_name "${CMAKE_MATCH_1}")
        set(_body "${CMAKE_MATCH_2}")
        set(_parent "${CMAKE_MATCH_3}")
        list(APPEND _node_names "${_name}")
        if(NOT _name MATCHES "^PSMSGR_([0-9]+)(\\.([0-9]+))?$")
            string(APPEND _errors "  node name not PSMSGR_<major>[.<minor>]: ${_name}\n")
            continue()
        endif()
        set(_node_major "${CMAKE_MATCH_1}")
        set(_node_minor "${CMAKE_MATCH_3}") # empty for the base node
        if(NOT _node_major EQUAL _major)
            string(APPEND _errors "  node ${_name} does not match major version ${_major}\n")
        endif()
        if(_node_minor STREQUAL "")
            if(_parent)
                string(APPEND _errors "  base node ${_name} has a parent\n")
            endif()
        else()
            if(NOT _parent)
                string(APPEND _errors "  node ${_name} has no parent\n")
            endif()
            if(_node_minor GREATER _minor)
                string(APPEND _errors "  node ${_name} is newer than version ${version}\n")
            endif()
        endif()
        string(REGEX REPLACE "local:.*" "" _global "${_body}")
        string(REPLACE "global:" "" _global "${_global}")
        if(_global MATCHES "[*?[]")
            string(APPEND _errors "  wildcard in node ${_name}\n")
        endif()
        string(REGEX MATCHALL "[A-Za-z0-9_]+" _node_syms "${_global}")
        foreach(_sym IN LISTS _node_syms)
            if(_sym IN_LIST _syms)
                string(APPEND _errors "  listed twice in ${map}: ${_sym}\n")
            endif()
            list(APPEND _syms "${_sym}")
            list(APPEND _versioned "${_sym}@@${_name}")
        endforeach()
    endforeach()
    set(${out_syms} "${_syms}" PARENT_SCOPE)
    set(${out_versioned} "${_versioned}" PARENT_SCOPE)
    set(${out_nodes} "${_node_names}" PARENT_SCOPE)
    set(${out_errors} "${_errors}" PARENT_SCOPE)
endfunction()

# Declarations are one line up to the "(": PSMSGR_API <type> psmsgr_x(...
function(psmsgr_read_declared include_dir out_syms)
    file(GLOB_RECURSE _headers "${include_dir}/*.h")
    set(_declared "")
    foreach(_header IN LISTS _headers)
        file(READ "${_header}" _text)
        # Comments declare nothing.
        string(REGEX REPLACE "/\\*([^*]|\\*+[^*/])*\\*+/" "" _text "${_text}")
        string(REGEX REPLACE "//[^\n]*" "" _text "${_text}")
        string(REGEX MATCHALL "PSMSGR_API[^;(\n]*[ *]psmsgr_[A-Za-z0-9_]+[ \t]*\\("
               _decls "${_text}")
        foreach(_decl IN LISTS _decls)
            string(REGEX MATCH "psmsgr_[A-Za-z0-9_]+[ \t]*\\($" _sym "${_decl}")
            string(REGEX REPLACE "[ \t]*\\($" "" _sym "${_sym}")
            list(APPEND _declared "${_sym}")
        endforeach()
    endforeach()
    set(${out_syms} "${_declared}" PARENT_SCOPE)
endfunction()
