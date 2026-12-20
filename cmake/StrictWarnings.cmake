function(drogon_apply_strict_warnings target)
    if(NOT WIN32 AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(${target} PRIVATE -Wall -Wextra -Werror)
    elseif(WIN32 AND CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
        # /W4 /WX mirrors the -Wall -Wextra -Werror policy on MSVC. The
        # disables below are narrowly targeted at warning classes that fire
        # on existing/vendored patterns we do not control:
        #   C4251: STL types in DLL-interface members (long-standing pattern)
        #   C4275: non-exported base used by an exported class
        #   C4100: unreferenced formal parameters (handler/callback signatures)
        # NOTE: this MSVC branch is newly added; no Windows CI job exercises
        # it yet (see docs — Windows coverage is roadmap).
        target_compile_options(${target} PRIVATE /W4 /WX /wd4251 /wd4275 /wd4100)
    endif()
endfunction()