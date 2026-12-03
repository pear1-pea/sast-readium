set(commit "")
set(source_dirty -1)
if(GIT_EXECUTABLE)
    execute_process(
        COMMAND "${GIT_EXECUTABLE}" -C "${SOURCE_DIR}" rev-parse --show-toplevel
        RESULT_VARIABLE root_result OUTPUT_VARIABLE root ERROR_QUIET
        OUTPUT_STRIP_TRAILING_WHITESPACE)
    file(REAL_PATH "${SOURCE_DIR}" source_root)
    if(root_result EQUAL 0 AND root STREQUAL source_root)
        execute_process(
            COMMAND "${GIT_EXECUTABLE}" -C "${SOURCE_DIR}" rev-parse --verify HEAD
            RESULT_VARIABLE commit_result OUTPUT_VARIABLE head ERROR_QUIET
            OUTPUT_STRIP_TRAILING_WHITESPACE)
        if(commit_result EQUAL 0 AND head MATCHES "^[0-9a-f]+$")
            set(commit "${head}")
            execute_process(
                COMMAND "${GIT_EXECUTABLE}" --no-optional-locks -C "${SOURCE_DIR}"
                    status --porcelain=v1 --untracked-files=normal --ignore-submodules=none
                RESULT_VARIABLE status_result OUTPUT_VARIABLE status ERROR_QUIET
                OUTPUT_STRIP_TRAILING_WHITESPACE)
            if(status_result EQUAL 0)
                set(source_dirty 0)
                if(NOT status STREQUAL "")
                    set(source_dirty 1)
                endif()
            endif()
        endif()
    endif()
endif()

file(CONFIGURE OUTPUT "${OUTPUT_FILE}" CONTENT [=[
#pragma once
namespace Rag::Eval {
inline constexpr char kBuildGitCommit[] = "@commit@";
inline constexpr int kBuildSourceDirty = @source_dirty@;
}
]=] @ONLY)
