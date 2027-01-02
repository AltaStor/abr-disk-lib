# SPDX-License-Identifier: Apache-2.0
# Copyright © 2026 Norvitex OÜ (AltaStor.com)
#
# Whether another checkout of vsphere-soap-lib is recent enough for this library.
#
# A program that uses vsphere-soap-lib itself builds abr-disk-lib against its own checkout, with VSPHERE_SOAP_LIB_DIR.
# That one may be newer than the submodule here, but has to contain the commit the submodule names, which is what this
# library is written for and tested with.
#
# It is a warning, and only where git can tell: a source archive has no history to ask.

function(abr_disk_git directory result output)
    execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${directory}" ${ARGN}
        RESULT_VARIABLE _result OUTPUT_VARIABLE _output ERROR_QUIET OUTPUT_STRIP_TRAILING_WHITESPACE)
    set(${result} "${_result}" PARENT_SCOPE)
    set(${output} "${_output}" PARENT_SCOPE)
endfunction()

function(abr_disk_check_soap_version library soap)
    get_filename_component(_own "${library}/vsphere-soap-lib" REALPATH)
    get_filename_component(_used "${soap}" REALPATH)
    find_package(Git QUIET)
    if(_own STREQUAL _used OR NOT GIT_FOUND)
        return()
    endif()

    abr_disk_git("${library}" _result _entry ls-tree HEAD vsphere-soap-lib)
    if(NOT _entry MATCHES "^160000 commit ([0-9a-f]+)")
        return()
    endif()
    set(_needed "${CMAKE_MATCH_1}")

    # A copy of the sources inside another repository would be answered for by that one.
    abr_disk_git("${soap}" _result _prefix rev-parse --show-prefix)
    if(NOT _result EQUAL 0 OR NOT _prefix STREQUAL "")
        return()
    endif()

    abr_disk_git("${soap}" _result _ignored merge-base --is-ancestor "${_needed}" HEAD)
    if(_result EQUAL 0)
        return()
    endif()
    abr_disk_git("${soap}" _ignored _shallow rev-parse --is-shallow-repository)
    if(_shallow STREQUAL "true")
        message(STATUS "abr-disk-lib: ${soap} is a shallow clone, so its version is not checked")
        return()
    endif()

    string(SUBSTRING "${_needed}" 0 7 _short)
    message(WARNING
        "abr-disk-lib needs vsphere-soap-lib ${_short} or later, and ${soap} does not contain that commit. "
        "Update it, or use the submodule of abr-disk-lib.")
endfunction()
