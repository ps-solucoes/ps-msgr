# SPDX-License-Identifier: Apache-2.0
#
# CPack project config of the Windows zip (CMakeLists.txt): the time of the
# zip's entries, unless the environment already gives one.
if(CPACK_PSMSGR_EPOCH AND NOT DEFINED ENV{SOURCE_DATE_EPOCH})
    set(ENV{SOURCE_DATE_EPOCH} "${CPACK_PSMSGR_EPOCH}")
endif()
