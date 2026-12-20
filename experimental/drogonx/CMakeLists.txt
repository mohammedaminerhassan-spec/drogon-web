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
if(OpenSSL_FOUND AND NOT OpenSSL_VERSION VERSION_GREATER_EQUAL 1.1.1h)
    message(WARNING "OpenSSL ${OpenSSL_VERSION} < 1.1.1h: SSL_OP_NO_RENEGOTIATION is unavailable; DrogonX TLS support disabled")
    set(OpenSSL_FOUND OFF)
endif()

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

    foreach(fuzzer IN ITEMS http_request http_response chunked_body websocket_frame websocket_session)
        add_executable(drogonx_fuzz_${fuzzer} fuzz/${fuzzer}_fuzz.cpp)
        target_link_libraries(drogonx_fuzz_${fuzzer} PRIVATE DrogonX::Runtime)
        target_compile_options(drogonx_fuzz_${fuzzer} PRIVATE
            -fsanitize=fuzzer,address,undefined -fno-omit-frame-pointer
            -Wall -Wextra -Wpedantic)
        target_link_options(drogonx_fuzz_${fuzzer} PRIVATE
            -fsanitize=fuzzer,address,undefined)
    endforeach()
endif()


set(DROGONX_WITH_OPENSSL OFF)
set(DROGONX_WITH_SQLITE3 OFF)
set(DROGONX_WITH_POSTGRESQL OFF)
set(DROGONX_WITH_SIMDJSON OFF)
if(OpenSSL_FOUND)
    set(DROGONX_WITH_OPENSSL ON)
endif()
if(TARGET SQLite::SQLite3)
    set(DROGONX_WITH_SQLITE3 ON)
endif()
if(TARGET PostgreSQL::PostgreSQL)
    set(DROGONX_WITH_POSTGRESQL ON)
endif()
if(TARGET simdjson::simdjson OR TARGET simdjson)
    set(DROGONX_WITH_SIMDJSON ON)
endif()

# Surface disabled optional features loudly so a green build is not mistaken
# for full coverage (tests for missing features compile to stubs).
if(NOT OpenSSL_FOUND)
    message(WARNING "OpenSSL not found: DrogonX TLS and TLS-dependent tests are disabled")
endif()
if(NOT TARGET SQLite::SQLite3)
    message(WARNING "SQLite3 not found: DrogonX SQLite DB support and tests are disabled")
endif()
if(NOT TARGET PostgreSQL::PostgreSQL)
    message(WARNING "PostgreSQL not found: DrogonX PostgreSQL DB support and tests are disabled")
endif()
if(NOT DROGONX_WITH_SIMDJSON)
    message(WARNING "simdjson not found: DrogonX JSON adapter support and tests are disabled")
endif()

set_target_properties(drogonx_runtime PROPERTIES EXPORT_NAME Runtime)
set_target_properties(drogonx_http PROPERTIES EXPORT_NAME HTTP)
set_target_properties(drogonx_net PROPERTIES EXPORT_NAME Net)
set_target_properties(drogonx_tls PROPERTIES EXPORT_NAME TLS)
set_target_properties(drogonx_server PROPERTIES EXPORT_NAME Server)
set_target_properties(drogonx_client PROPERTIES EXPORT_NAME Client)
set_target_properties(drogonx_websocket PROPERTIES EXPORT_NAME WebSocket)
set_target_properties(drogonx_db PROPERTIES EXPORT_NAME DB)
set_target_properties(drogonx_sqlite PROPERTIES EXPORT_NAME SQLite)
set_target_properties(drogonx_postgres PROPERTIES EXPORT_NAME Postgres)
set_target_properties(drogonx_json PROPERTIES EXPORT_NAME Json)

set(DROGONX_INSTALL_TARGETS
    drogonx_runtime drogonx_http drogonx_net drogonx_tls
    drogonx_server drogonx_client drogonx_websocket
    drogonx_db drogonx_sqlite drogonx_postgres drogonx_json)
if(TARGET drogonx_io_uring)
    set_target_properties(drogonx_io_uring PROPERTIES EXPORT_NAME IoUring)
    list(APPEND DROGONX_INSTALL_TARGETS drogonx_io_uring)
endif()

configure_package_config_file(
    cmake/DrogonXConfig.cmake.in
    "${CMAKE_CURRENT_BINARY_DIR}/DrogonXConfig.cmake"
    INSTALL_DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/DrogonX")
write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/DrogonXConfigVersion.cmake"
    VERSION "${PROJECT_VERSION}"
    COMPATIBILITY SameMajorVersion)

install(TARGETS ${DROGONX_INSTALL_TARGETS}
    EXPORT DrogonXTargets)
install(DIRECTORY include/
    DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")
install(EXPORT DrogonXTargets
    FILE DrogonXTargets.cmake
    NAMESPACE DrogonX::
    DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/DrogonX")
install(FILES
    "${CMAKE_CURRENT_BINARY_DIR}/DrogonXConfig.cmake"
    "${CMAKE_CURRENT_BINARY_DIR}/DrogonXConfigVersion.cmake"
    DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/DrogonX")
