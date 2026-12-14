cmake_minimum_required(VERSION 3.20)
project(drogonx_runtime_foundation VERSION 0.1.0 LANGUAGES CXX)

include(CTest)
find_package(Threads REQUIRED)

add_library(drogonx_runtime INTERFACE)
add_library(DrogonX::Runtime ALIAS drogonx_runtime)
target_compile_features(drogonx_runtime INTERFACE cxx_std_20)
target_include_directories(drogonx_runtime INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_compile_definitions(drogonx_runtime INTERFACE _GNU_SOURCE)
endif()

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(drogonx_runtime INTERFACE -Wall -Wextra -Wpedantic)
endif()

if(BUILD_TESTING)
    add_executable(drogonx_runtime_tests tests/runtime_tests.cpp)
    target_link_libraries(drogonx_runtime_tests PRIVATE DrogonX::Runtime Threads::Threads)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(drogonx_runtime_tests PRIVATE -Wall -Wextra -Wpedantic -Werror)
    endif()
    add_test(NAME drogonx_runtime_tests COMMAND drogonx_runtime_tests)
endif()
