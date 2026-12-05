# SPDX-License-Identifier: MIT
# Build version: VERSION plus `git describe`, the same rule as tools/fefw_version.py.
#   HEAD at tag v<VERSION>, clean -> 0.4.0;  other commits -> 0.4.0+5.gab12cde;  local edits -> ...dirty
# Sets FEFW_VERSION_RELEASE (VERSION), FEFW_VERSION_FULL, FEFW_VERSION_COMMITS (-1 = unknown),
# FEFW_VERSION_COMMIT and FEFW_VERSION_DIRTY in the caller's scope.

function(fefw_compute_version repo_dir)
    file(STRINGS "${repo_dir}/VERSION" _base LIMIT_COUNT 1)
    string(STRIP "${_base}" _base)
    set(_full "${_base}")
    set(_commits 0)
    set(_commit "")
    set(_dirty OFF)

    find_package(Git QUIET)
    if(GIT_FOUND)
        execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${repo_dir}" rev-parse HEAD
                        OUTPUT_VARIABLE _commit OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET RESULT_VARIABLE _rc)
        if(NOT _rc EQUAL 0)
            set(_commit "")
        endif()
    endif()
    if(_commit)
        execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${repo_dir}" describe --tags --match "v[0-9]*" --long
                                --dirty --abbrev=7
                        OUTPUT_VARIABLE _desc OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET RESULT_VARIABLE _rc)
        if(_rc EQUAL 0 AND _desc MATCHES "^(v.+)-([0-9]+)-g([0-9a-f]+)(-dirty)?$")
            set(_tag "${CMAKE_MATCH_1}")
            set(_commits "${CMAKE_MATCH_2}")
            set(_sha "${CMAKE_MATCH_3}")
            if(CMAKE_MATCH_4)
                set(_dirty ON)
            endif()
            if(NOT (_tag STREQUAL "v${_base}" AND _commits EQUAL 0 AND NOT _dirty))
                set(_full "${_base}+${_commits}.g${_sha}")
            endif()
        else()  # no reachable tag (shallow clone)
            set(_commits -1)
            string(SUBSTRING "${_commit}" 0 7 _sha)
            execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${repo_dir}" status --porcelain --untracked-files=no
                            OUTPUT_VARIABLE _st OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
            if(_st)
                set(_dirty ON)
            endif()
            set(_full "${_base}+g${_sha}")
        endif()
        if(_dirty)
            string(APPEND _full ".dirty")
        endif()
        # Reconfigure (and so re-stamp the version) after every commit / checkout.
        execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${repo_dir}" rev-parse --path-format=absolute
                                --git-path logs/HEAD
                        OUTPUT_VARIABLE _reflog OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
        if(_reflog AND EXISTS "${_reflog}")
            set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_reflog}")
        endif()
    endif()

    set(FEFW_VERSION_RELEASE "${_base}" PARENT_SCOPE)
    set(FEFW_VERSION_FULL "${_full}" PARENT_SCOPE)
    set(FEFW_VERSION_COMMITS "${_commits}" PARENT_SCOPE)
    set(FEFW_VERSION_COMMIT "${_commit}" PARENT_SCOPE)
    set(FEFW_VERSION_DIRTY "${_dirty}" PARENT_SCOPE)
endfunction()
