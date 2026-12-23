# Writes generated/git_sha.c (from cmake/git_sha.c.in) with the commit the
# tree is at, run as a script (cmake -P) at configure time and on every build,
# so a rebuild after a commit stamps the new hash without a reconfigure.
# configure_file leaves the file alone when its text is unchanged, so an
# unchanged commit recompiles nothing.
#
# Inputs (-D): SRC_DIR (the source tree), IN (the template), OUT (the file).
# GIT_SHA_GIVEN=1 with GIT_SHA: a hash passed to cmake (the Docker build, whose
# context has no .git) is stamped as given; an empty one stamps "unknown".
#
# A tree with uncommitted changes to tracked files stamps "<hash>-dirty":
# the binary isn't that commit.  Untracked files don't count.

if(NOT GIT_SHA_GIVEN)
    execute_process(
        COMMAND git rev-parse --short HEAD
        WORKING_DIRECTORY ${SRC_DIR}
        OUTPUT_VARIABLE GIT_SHA
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
        RESULT_VARIABLE git_sha_result
    )
    if(NOT git_sha_result EQUAL 0)
        set(GIT_SHA "unknown")
    else()
        execute_process(
            COMMAND git status --porcelain --untracked-files=no
            WORKING_DIRECTORY ${SRC_DIR}
            OUTPUT_VARIABLE git_changes
            ERROR_QUIET
        )
        if(NOT git_changes STREQUAL "")
            string(APPEND GIT_SHA "-dirty")
        endif()
    endif()
endif()

if(GIT_SHA STREQUAL "")
    set(GIT_SHA "unknown")
endif()

configure_file(${IN} ${OUT} @ONLY)
