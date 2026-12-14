cmake_minimum_required(VERSION 3.20)
project(drogonx_runtime_foundation VERSION 0.2.0 LANGUAGES CXX)

include(CTest)
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
find_package(Threads REQUIRED)
find_package(simdjson CONFIG QUIET)
find_package(SQLite3 QUIET)
find_package(PostgreSQL QUIET)
find_package(OpenSSL QUIET)

add_library(drogonx_runtime INTERFACE)
add_library(DrogonX::Runtime ALIAS drogonx_runtime)
target_compile_features(drogonx_runtime INTERFACE cxx_std_20)
target_include_directories(drogonx_runtime INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>)

add_library(drogonx_http INTERFACE)
add_library(DrogonX::HTTP ALIAS drogonx_http)
target_link_libraries(drogonx_http INTERFACE DrogonX::Runtime)

add_library(drogonx_net INTERFACE)
add_library(DrogonX::Net ALIAS drogonx_net)
target_link_libraries(drogonx_net INTERFACE DrogonX::Runtime)

add_library(drogonx_tls INTERFACE)
add_library(DrogonX::TLS ALIAS drogonx_tls)
target_link_libraries(drogonx_tls INTERFACE DrogonX::Net)
if(OpenSSL_FOUND)
    target_link_libraries(drogonx_tls INTERFACE OpenSSL::SSL OpenSSL::Crypto)
    target_compile_definitions(drogonx_tls INTERFACE DROGONX_HAS_OPENSSL=1)
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_library(drogonx_io_uring INTERFACE)
    add_library(DrogonX::IoUring ALIAS drogonx_io_uring)
    target_link_libraries(drogonx_io_uring INTERFACE DrogonX::Net)
endif()

add_library(drogonx_server INTERFACE)
add_library(DrogonX::Server ALIAS drogonx_server)
target_link_libraries(drogonx_server INTERFACE DrogonX::HTTP DrogonX::Net DrogonX::TLS)

add_library(drogonx_client INTERFACE)
add_library(DrogonX::Client ALIAS drogonx_client)
target_link_libraries(drogonx_client INTERFACE DrogonX::HTTP DrogonX::Net DrogonX::TLS)

add_library(drogonx_websocket INTERFACE)
add_library(DrogonX::WebSocket ALIAS drogonx_websocket)
target_link_libraries(drogonx_websocket INTERFACE DrogonX::HTTP DrogonX::TLS)
target_link_libraries(drogonx_server INTERFACE drogonx_websocket)

add_library(drogonx_db INTERFACE)
add_library(DrogonX::DB ALIAS drogonx_db)
target_link_libraries(drogonx_db INTERFACE DrogonX::Runtime)

add_library(drogonx_sqlite INTERFACE)
add_library(DrogonX::SQLite ALIAS drogonx_sqlite)
target_link_libraries(drogonx_sqlite INTERFACE DrogonX::DB)
if(TARGET SQLite::SQLite3)
    target_link_libraries(drogonx_sqlite INTERFACE SQLite::SQLite3)
    target_compile_definitions(drogonx_sqlite INTERFACE DROGONX_HAS_SQLITE3=1)
endif()

add_library(drogonx_postgres INTERFACE)
add_library(DrogonX::Postgres ALIAS drogonx_postgres)
target_link_libraries(drogonx_postgres INTERFACE DrogonX::DB)
if(TARGET PostgreSQL::PostgreSQL)
    target_link_libraries(drogonx_postgres INTERFACE PostgreSQL::PostgreSQL)
    target_compile_definitions(drogonx_postgres INTERFACE DROGONX_HAS_LIBPQ=1)
endif()

add_library(drogonx_json INTERFACE)
add_library(DrogonX::Json ALIAS drogonx_json)
target_link_libraries(drogonx_json INTERFACE DrogonX::Runtime)

add_library(drogonx_framework INTERFACE)
add_library(DrogonX::Framework ALIAS drogonx_framework)
target_link_libraries(drogonx_framework INTERFACE
    DrogonX::Runtime DrogonX::HTTP DrogonX::Net
    DrogonX::Server DrogonX::Client DrogonX::TLS DrogonX::WebSocket
    DrogonX::DB DrogonX::SQLite DrogonX::Postgres DrogonX::Json
    Threads::Threads)
if(TARGET DrogonX::IoUring)
    target_link_libraries(drogonx_framework INTERFACE DrogonX::IoUring)
endif()
if(TARGET simdjson::simdjson)
    target_link_libraries(drogonx_json INTERFACE simdjson::simdjson)
    target_compile_definitions(drogonx_json INTERFACE DROGONX_HAS_SIMDJSON=1)
elseif(TARGET simdjson)
    target_link_libraries(drogonx_json INTERFACE simdjson)
    target_compile_definitions(drogonx_json INTERFACE DROGONX_HAS_SIMDJSON=1)
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_compile_definitions(drogonx_runtime INTERFACE _GNU_SOURCE)
endif()

foreach(target drogonx_runtime drogonx_http drogonx_net drogonx_server drogonx_client drogonx_tls drogonx_websocket drogonx_db drogonx_sqlite drogonx_postgres drogonx_json)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(${target} INTERFACE -Wall -Wextra -Wpedantic)
    endif()
endforeach()

if(BUILD_TESTING)
    add_executable(drogonx_runtime_tests tests/runtime_tests.cpp)
    target_link_libraries(drogonx_runtime_tests PRIVATE
        DrogonX::Runtime DrogonX::HTTP DrogonX::Net DrogonX::Server DrogonX::Client DrogonX::TLS
        DrogonX::WebSocket DrogonX::DB DrogonX::SQLite DrogonX::Postgres DrogonX::Json Threads::Threads)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(drogonx_runtime_tests PRIVATE -Wall -Wextra -Wpedantic -Werror)
    endif()
    add_test(NAME drogonx_runtime_tests COMMAND drogonx_runtime_tests)
endif()


option(DROGONX_BUILD_BENCHMARKS "Build standalone DrogonX benchmarks" OFF)
option(DROGONX_BUILD_FUZZERS "Build libFuzzer targets (Clang only)" OFF)

if(DROGONX_BUILD_BENCHMARKS)
    add_executable(drogonx_http1_bench benchmarks/http1_server_bench.cpp)
    target_link_libraries(drogonx_http1_bench PRIVATE
        DrogonX::Runtime DrogonX::HTTP DrogonX::Net
        DrogonX::Server DrogonX::Client Threads::Threads)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(drogonx_http1_bench PRIVATE -O3 -DNDEBUG -Wall -Wextra -Wpedantic)
    endif()
endif()

if(DROGONX_BUILD_FUZZERS)
    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        message(FATAL_ERROR "DROGONX_BUILD_FUZZERS requires Clang with libFuzzer")
    endif()

    foreach(fuzzer IN ITEMS http_request chunked_body websocket_frame)
        add_executable(drogonx_fuzz_${fuzzer} fuzz/${fuzzer}_fuzz.cpp)
        target_link_libraries(drogonx_fuzz_${fuzzer} PRIVATE DrogonX::Runtime)
        target_compile_options(drogonx_fuzz_${fuzzer} PRIVATE
            -fsanitize=fuzzer,address,undefined -fno-omit-frame-pointer
            -Wall -Wextra -Wpedantic)
        target_link_options(drogonx_fuzz_${fuzzer} PRIVATE
            -fsanitize=fuzzer,address,undefined)
    endforeach()
endif()

# Installable CMake package.
set_target_properties(drogonx_runtime PROPERTIES EXPORT_NAME Runtime)
set_target_properties(drogonx_http PROPERTIES EXPORT_NAME HTTP)
set_target_properties(drogonx_net PROPERTIES EXPORT_NAME Net)
set_target_properties(drogonx_server PROPERTIES EXPORT_NAME Server)
set_target_properties(drogonx_client PROPERTIES EXPORT_NAME Client)
set_target_properties(drogonx_tls PROPERTIES EXPORT_NAME TLS)
set_target_properties(drogonx_websocket PROPERTIES EXPORT_NAME WebSocket)
set_target_properties(drogonx_db PROPERTIES EXPORT_NAME DB)
set_target_properties(drogonx_sqlite PROPERTIES EXPORT_NAME SQLite)
set_target_properties(drogonx_postgres PROPERTIES EXPORT_NAME Postgres)
set_target_properties(drogonx_json PROPERTIES EXPORT_NAME Json)
set_target_properties(drogonx_framework PROPERTIES EXPORT_NAME Framework)

if(TARGET drogonx_io_uring)
    set_target_properties(drogonx_io_uring PROPERTIES EXPORT_NAME IoUring)
endif()

set(DROGONX_PACKAGE_NEEDS_OPENSSL OFF)
set(DROGONX_PACKAGE_NEEDS_SQLITE3 OFF)
set(DROGONX_PACKAGE_NEEDS_POSTGRESQL OFF)
set(DROGONX_PACKAGE_NEEDS_SIMDJSON OFF)
if(OpenSSL_FOUND)
    set(DROGONX_PACKAGE_NEEDS_OPENSSL ON)
endif()
if(TARGET SQLite::SQLite3)
    set(DROGONX_PACKAGE_NEEDS_SQLITE3 ON)
endif()
if(TARGET PostgreSQL::PostgreSQL)
    set(DROGONX_PACKAGE_NEEDS_POSTGRESQL ON)
endif()
if(TARGET simdjson::simdjson OR TARGET simdjson)
    set(DROGONX_PACKAGE_NEEDS_SIMDJSON ON)
endif()

set(DROGONX_INSTALL_CMAKEDIR "${CMAKE_INSTALL_LIBDIR}/cmake/DrogonX")
configure_package_config_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/DrogonXConfig.cmake.in"
    "${CMAKE_CURRENT_BINARY_DIR}/DrogonXConfig.cmake"
    INSTALL_DESTINATION "${DROGONX_INSTALL_CMAKEDIR}")
write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/DrogonXConfigVersion.cmake"
    VERSION "${PROJECT_VERSION}"
    COMPATIBILITY SameMajorVersion)

install(TARGETS
    drogonx_runtime drogonx_http drogonx_net drogonx_server drogonx_client
    drogonx_tls drogonx_websocket drogonx_db drogonx_sqlite drogonx_postgres
    drogonx_json drogonx_framework
    EXPORT DrogonXTargets)
if(TARGET drogonx_io_uring)
    install(TARGETS drogonx_io_uring EXPORT DrogonXTargets)
endif()

install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/include/"
    DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")
install(EXPORT DrogonXTargets
    FILE DrogonXTargets.cmake
    NAMESPACE DrogonX::
    DESTINATION "${DROGONX_INSTALL_CMAKEDIR}")
install(FILES
    "${CMAKE_CURRENT_BINARY_DIR}/DrogonXConfig.cmake"
    "${CMAKE_CURRENT_BINARY_DIR}/DrogonXConfigVersion.cmake"
    DESTINATION "${DROGONX_INSTALL_CMAKEDIR}")
