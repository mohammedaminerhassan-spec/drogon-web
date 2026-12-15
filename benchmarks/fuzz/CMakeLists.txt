# libFuzzer smoke drivers, built only with -DDROGON_BUILD_FUZZ=ON.
# Flags mirror experimental/drogonx/CMakeLists.txt (DROGONX_BUILD_FUZZERS):
# libFuzzer requires Clang, so with any other compiler the targets are
# skipped with a STATUS message instead of failing configure.

if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    message(STATUS "DROGON_BUILD_FUZZ requires Clang with libFuzzer; "
                   "skipping fuzz targets (compiler: ${CMAKE_CXX_COMPILER_ID})")
    return()
endif()

foreach(fuzzer IN ITEMS json_parse http_request_parse)
    add_executable(fuzz_${fuzzer} fuzz_${fuzzer}.cc)
    target_link_libraries(fuzz_${fuzzer} PRIVATE Drogon::Drogon)
    target_compile_options(fuzz_${fuzzer} PRIVATE
        -fsanitize=fuzzer,address,undefined -fno-omit-frame-pointer
        -Wall -Wextra -Wpedantic)
    target_link_options(fuzz_${fuzzer} PRIVATE
        -fsanitize=fuzzer,address,undefined)
    set_property(TARGET fuzz_${fuzzer} PROPERTY CXX_STANDARD ${DROGON_CXX_STANDARD})
    set_property(TARGET fuzz_${fuzzer} PROPERTY CXX_STANDARD_REQUIRED ON)
    set_property(TARGET fuzz_${fuzzer} PROPERTY CXX_EXTENSIONS OFF)
endforeach()
