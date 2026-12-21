cmake_minimum_required(VERSION 3.5...3.31)

project(drogon)

message(STATUS "compiler: " ${CMAKE_CXX_COMPILER_ID})

option(BUILD_CTL "Build drogon_ctl" ON)
option(BUILD_ORM "Build orm" ON)
option(COZ_PROFILING "Use coz for profiling" OFF)
option(BUILD_SHARED_LIBS "Build drogon as a shared lib" OFF)
option(DROGON_USE_BOOST_UUID "Use Boost.UUID instead of the OS uuid library" OFF)
option(BUILD_DOC "Build Doxygen documentation" OFF)
option(BUILD_BROTLI "Build Brotli" ON)
option(BUILD_ZSTD "Build Zstandard" ON)
option(BUILD_YAML_CONFIG "Build yaml config" ON)
option(USE_STATIC_LIBS_ONLY "Use only static libraries as dependencies" OFF)
if(NOT DEFINED DEFAULT_SOURCE_EXTENSION)
    set(DEFAULT_SOURCE_EXTENSION "cc" CACHE STRING "Default source file extension for drogon_ctl (e.g., cc, cpp, cxx)")
endif()
if(NOT DEFINED DEFAULT_HEADER_EXTENSION)
    set(DEFAULT_HEADER_EXTENSION "h" CACHE STRING "Default header file extension for drogon_ctl (e.g., h, hpp, hxx)")
endif()

include(CMakeDependentOption)
CMAKE_DEPENDENT_OPTION(BUILD_POSTGRESQL "Build with postgresql support" ON "BUILD_ORM" OFF)
CMAKE_DEPENDENT_OPTION(LIBPQ_BATCH_MODE "Use batch mode for libpq" ON "BUILD_POSTGRESQL" OFF)
CMAKE_DEPENDENT_OPTION(BUILD_MYSQL "Build with mysql support" ON "BUILD_ORM" OFF)
CMAKE_DEPENDENT_OPTION(BUILD_SQLITE "Build with sqlite3 support" ON "BUILD_ORM" OFF)
CMAKE_DEPENDENT_OPTION(BUILD_ORACLE "Build with Oracle support through ODBC" OFF "BUILD_ORM" OFF)
CMAKE_DEPENDENT_OPTION(BUILD_MSSQL "Build with MSSQL support through ODBC" OFF "BUILD_ORM" OFF)
CMAKE_DEPENDENT_OPTION(BUILD_REDIS "Build with redis support" ON "BUILD_ORM" OFF)
option(USE_SPDLOG "Allow using the spdlog logging library" OFF)
option(DROGON_BUILD_BENCHMARKS "Build the benchmark server (benchmarks/bench_server.cc)" OFF)
option(DROGON_BUILD_FUZZ "Build the libFuzzer smoke drivers in benchmarks/fuzz (requires Clang)" OFF)
option(DROGON_BUILD_EXAMPLES "Build the example programs in examples/" OFF)
option(DROGON_USE_IO_URING "Use the io_uring poller (Linux only, requires liburing)" OFF)
option(DROGON_USE_HTTP3 "Build the HTTP/3 (QUIC) listener scaffold (Linux only, requires ngtcp2 and nghttp3)" OFF)
option(DROGON_BUILD_MCP "Build the MCP client/server extension" ON)
CMAKE_DEPENDENT_OPTION(DROGON_BUILD_AI "Build the AI LLM gateway extension (requires DROGON_BUILD_MCP)" ON "DROGON_BUILD_MCP" OFF)
option(DROGON_BUILD_GRAPHQL "Build the GraphQL schema/executor extension" ON)
option(DROGON_BUILD_MEDIA "Build the live-media engine extension (HLS/DASH/ingest/handler)" ON)
option(DROGON_BUILD_S3 "Build the S3/GCS/Azure blob storage client extensions" ON)
option(DROGON_BUILD_GRPC "Build the gRPC client/server extension (skipped shim when OFF or libgrpc++ absent)" ON)
option(DROGON_BUILD_HTTP_NOSQL "Build the HTTP NoSQL client extensions (ClickHouse/Elasticsearch/Meilisearch/Qdrant/Milvus)" ON)
option(DROGON_USE_FFMPEG "Enable optional FFmpeg transcoding hooks for the live-media engine (requires libavformat/libavcodec/libavutil)" OFF)
option(DROGON_USE_SRT "Enable optional SRT ingest hooks for the live-media engine (requires libsrt)" OFF)
option(DROGON_USE_WASMTIME "Use the Wasmtime wasm runtime (requires libwasmtime and wasmtime.h)" OFF)
set(DROGON_WASMTIME_PREFIX "" CACHE PATH "Prefix of a wasmtime C-API install, e.g. $HOME/opt/wasmtime (layout: include/wasmtime.h, lib/libwasmtime.so)")
option(DROGON_HARDENED_BUILD "Apply hardened compiler and linker flags (Linux, GNU/Clang only)" OFF)
option(DROGON_ENABLE_BLOCKING_DETECTOR "Enable the event-loop blocking detector (development aid)" OFF)
option(DROGON_PERF_NATIVE "Build with -march=native -O3 (non-portable; the default build stays portable)" OFF)
option(DROGON_LTO "Enable link-time optimization when supported (never on by default)" OFF)
option(DROGON_USE_MIMALLOC "Use the mimalloc allocator when available" OFF)
option(DROGON_USE_JEMALLOC "Use the jemalloc allocator when available" OFF)
option(DROGON_SANITIZE_ASAN "Build with AddressSanitizer" OFF)
option(DROGON_SANITIZE_UBSAN "Build with UndefinedBehaviorSanitizer" OFF)
option(DROGON_SANITIZE_TSAN "Build with ThreadSanitizer" OFF)
set(DROGON_PGO_GENERATE "" CACHE STRING "Directory for PGO instrumentation data generation")
set(DROGON_PGO_USE "" CACHE STRING "Directory with PGO profile data to use")

set(DROGON_MAJOR_VERSION 1)
set(DROGON_MINOR_VERSION 9)
set(DROGON_PATCH_VERSION 14)
set(DROGON_VERSION
    ${DROGON_MAJOR_VERSION}.${DROGON_MINOR_VERSION}.${DROGON_PATCH_VERSION})
set(DROGON_VERSION_STRING "${DROGON_VERSION}")

include(GNUInstallDirs)
set(INSTALL_LIB_DIR ${CMAKE_INSTALL_LIBDIR} CACHE PATH "Installation directory for libraries")
set(INSTALL_BIN_DIR ${CMAKE_INSTALL_BINDIR} CACHE PATH "Installation directory for executables")
set(INSTALL_INCLUDE_DIR ${CMAKE_INSTALL_INCLUDEDIR} CACHE PATH "Installation directory for header files")
set(DEF_INSTALL_DROGON_CMAKE_DIR ${CMAKE_INSTALL_LIBDIR}/cmake/Drogon)
set(INSTALL_DROGON_CMAKE_DIR ${DEF_INSTALL_DROGON_CMAKE_DIR}
    CACHE PATH "Installation directory for cmake files")

if (CMAKE_CXX_COMPILER_ID MATCHES "MSVC")
  message(STATUS "You are using MSVC. Forcing to use UTF-8")
  add_compile_options("$<$<C_COMPILER_ID:MSVC>:/utf-8>")
  add_compile_options("$<$<CXX_COMPILER_ID:MSVC>:/utf-8>")
  if (MSVC_VERSION GREATER_EQUAL 1914)
    add_compile_options("/Zc:__cplusplus")
  endif()
endif ()

add_library(${PROJECT_NAME})
if (BUILD_SHARED_LIBS)
    find_package(Threads)
    list(FIND CMAKE_PLATFORM_IMPLICIT_LINK_DIRECTORIES
        "${CMAKE_INSTALL_PREFIX}/${INSTALL_LIB_DIR}" isSystemDir)
    if ("${isSystemDir}" STREQUAL "-1")
        set(CMAKE_INSTALL_RPATH "${CMAKE_INSTALL_PREFIX}/${INSTALL_LIB_DIR}")
    endif ("${isSystemDir}" STREQUAL "-1")
    set_target_properties(${PROJECT_NAME} PROPERTIES
        VERSION ${DROGON_VERSION}
        SOVERSION ${DROGON_MAJOR_VERSION})
    target_link_libraries(${PROJECT_NAME} PUBLIC Threads::Threads)
    if (WIN32)
        target_link_libraries(${PROJECT_NAME} PUBLIC rpcrt4 crypt32 advapi32 ws2_32)
        if (CMAKE_CXX_COMPILER_ID MATCHES MSVC)
            target_compile_options(${PROJECT_NAME} PUBLIC /wd4251 /wd4275)
        endif ()
    endif ()
endif (BUILD_SHARED_LIBS)

if(USE_STATIC_LIBS_ONLY)
    set(CMAKE_FIND_LIBRARY_SUFFIXES "${CMAKE_STATIC_LIBRARY_SUFFIX}")
endif(USE_STATIC_LIBS_ONLY)

if(USE_SPDLOG)
  find_package(spdlog CONFIG)
  if(spdlog_FOUND)
    message(STATUS "spdlog found!")
    target_link_libraries(${PROJECT_NAME} PUBLIC spdlog::spdlog_header_only)
    target_compile_definitions(${PROJECT_NAME} PUBLIC DROGON_SPDLOG_SUPPORT SPDLOG_FMT_EXTERNAL FMT_HEADER_ONLY)
  endif(spdlog_FOUND)
endif(USE_SPDLOG)

# ---- StrictWarnings (formerly cmake/StrictWarnings.cmake) ----
function(drogon_apply_strict_warnings target)
    if(NOT WIN32 AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(${target} PRIVATE -Wall -Wextra -Werror)
    elseif(WIN32 AND CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
        target_compile_options(${target} PRIVATE /W4 /WX /wd4251 /wd4275 /wd4100)
    endif()
endfunction()
drogon_apply_strict_warnings(${PROJECT_NAME})

include(GenerateExportHeader)
generate_export_header(${PROJECT_NAME} EXPORT_FILE_NAME ${CMAKE_CURRENT_BINARY_DIR}/exports/drogon/exports.h)

# ---- DrogonUtilities (formerly cmake/DrogonUtilities.cmake) ----
function(drogon_create_views arg)
  if(ARGC LESS 3)
    message(STATUS "arguments error when calling drogon_create_views")
    return()
  endif()
  file(MAKE_DIRECTORY ${ARGV2})
  file(GLOB_RECURSE SCP_LIST ${ARGV1}/*.csp)
  foreach(cspFile ${SCP_LIST})
    file(RELATIVE_PATH
         inFile
         ${CMAKE_CURRENT_SOURCE_DIR}
         ${cspFile})
    if(ARGC GREATER 3 AND ARGV3)
      string(REPLACE "/"
                     "_"
                     f1
                     ${inFile})
      string(REPLACE "\\"
                     "_"
                     f2
                     ${f1})
      string(REPLACE ".csp"
                     ""
                     outputFile
                     ${f2})
      set(p2ns "")
      if("${ARGV3}" STREQUAL "TRUE")
        set(p2ns "--path-to-namespace")
      endif()
      if ( (ARGC EQUAL 5) AND ( NOT "${ARGV4}" STREQUAL "") )
        string(REPLACE "::" "_" nSpace ${ARGV4})
        set(outputFile "${nSpace}_${outputFile}")
        set(ns -n ${ARGV4})
      else()
        set(ns "")
      endif()
      add_custom_command(OUTPUT ${ARGV2}/${outputFile}.${DEFAULT_HEADER_EXTENSION} ${ARGV2}/${outputFile}.${DEFAULT_SOURCE_EXTENSION}
                         COMMAND drogon_ctl
                                 ARGS
                                 create
                                 view
                                 ${inFile}
                                 ${p2ns}
                                 -o
                                 ${ARGV2}
                                 ${ns}
                         DEPENDS ${cspFile}
                         WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
                         VERBATIM)
      set(VIEWSRC ${VIEWSRC} ${ARGV2}/${outputFile}.${DEFAULT_SOURCE_EXTENSION})
    else()
      get_filename_component(classname ${cspFile} NAME_WE)
      add_custom_command(OUTPUT ${ARGV2}/${classname}.${DEFAULT_HEADER_EXTENSION} ${ARGV2}/${classname}.${DEFAULT_SOURCE_EXTENSION}
                         COMMAND drogon_ctl
                                 ARGS
                                 create
                                 view
                                 ${inFile}
                                 -o
                                 ${ARGV2}
                         DEPENDS ${cspFile}
                         WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
                         VERBATIM)
      set(VIEWSRC ${VIEWSRC} ${ARGV2}/${classname}.${DEFAULT_SOURCE_EXTENSION})
    endif()
  endforeach()
  target_sources(${ARGV0} PRIVATE ${VIEWSRC})
endfunction(drogon_create_views)

function(ParseAndAddDrogonTests target_name)
  file(GLOB _drogon_test_sources CONFIGURE_DEPENDS
       ${CMAKE_CURRENT_SOURCE_DIR}/*.cc
       ${CMAKE_CURRENT_SOURCE_DIR}/*.cpp
       ${CMAKE_CURRENT_SOURCE_DIR}/*.cxx)
  if(NOT _drogon_test_sources)
    message(WARNING
      "ParseAndAddDrogonTests(${target_name}): no test sources found in "
      "${CMAKE_CURRENT_SOURCE_DIR}; no test executable created")
    return()
  endif()
  set(_drogon_test_exe "${target_name}_tests")
  if(NOT TARGET ${_drogon_test_exe})
    add_executable(${_drogon_test_exe} ${_drogon_test_sources})
    if(TARGET Drogon::Drogon)
      target_link_libraries(${_drogon_test_exe} PRIVATE Drogon::Drogon)
    elseif(TARGET drogon)
      target_link_libraries(${_drogon_test_exe} PRIVATE drogon)
    else()
      message(WARNING
        "ParseAndAddDrogonTests(${target_name}): neither Drogon::Drogon "
        "nor drogon target found; ${_drogon_test_exe} created unlinked")
    endif()
  endif()
  enable_testing()
  add_test(NAME ${_drogon_test_exe} COMMAND ${_drogon_test_exe})
endfunction(ParseAndAddDrogonTests)

include(CheckIncludeFileCXX)
include(FindPackageHandleStandardArgs)

check_include_file_cxx(any HAS_ANY)
check_include_file_cxx(string_view HAS_STRING_VIEW)
if(NOT MSVC)
    set(_drogon_save_required_flags "${CMAKE_REQUIRED_FLAGS}")
    set(CMAKE_REQUIRED_FLAGS "-std=c++20")
    check_include_file_cxx(coroutine HAS_COROUTINE)
    set(CMAKE_REQUIRED_FLAGS "${_drogon_save_required_flags}")
    unset(_drogon_save_required_flags)
else()
    check_include_file_cxx(coroutine HAS_COROUTINE)
endif()
if (NOT "${CMAKE_CXX_STANDARD}" STREQUAL "")
    set(DROGON_CXX_STANDARD ${CMAKE_CXX_STANDARD})
elseif (HAS_ANY AND HAS_STRING_VIEW AND HAS_COROUTINE)
    set(DROGON_CXX_STANDARD 20)
else ()
    set(DROGON_CXX_STANDARD 17)
endif ()
target_include_directories(
        ${PROJECT_NAME}
        PUBLIC
        $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/networking>)
target_include_directories(
    ${PROJECT_NAME}
    PUBLIC $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/lib/inc>
    $<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}/lib/inc>
    $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/lib/orm_lib/inc>
    $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/lib/orm_lib/nosql_lib/redis/inc>
    $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/lib/orm_lib/nosql_lib/mongodb/inc>
    $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/lib/orm_lib/nosql_lib/clickhouse/inc>
    $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/lib/orm_lib/nosql_lib/kafka/inc>
    $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/lib/orm_lib/nosql_lib/rabbitmq/inc>
    $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/lib/orm_lib/nosql_lib/elasticsearch/inc>
    $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/lib/orm_lib/nosql_lib/meilisearch/inc>
    $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/lib/orm_lib/nosql_lib/qdrant/inc>
    $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/lib/orm_lib/nosql_lib/milvus/inc>
    $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/lib/grpc_lib/inc>
    $<BUILD_INTERFACE:${PROJECT_BINARY_DIR}>
    $<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}/exports>
    $<INSTALL_INTERFACE:${INSTALL_INCLUDE_DIR}>)

if (WIN32 AND EXISTS "${PROJECT_SOURCE_DIR}/third_party/mman-win32")
    target_include_directories(
        ${PROJECT_NAME}
        PRIVATE $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/third_party/mman-win32>)
endif ()

add_library(Drogon::Drogon ALIAS ${PROJECT_NAME})
set(ULTRANTOR_DIR ${PROJECT_SOURCE_DIR}/networking)
option(BUILD_C-ARES "Build C-ARES" ON)
set(ULTRANTOR_USE_TLS
    ""
    CACHE STRING "TLS provider for ultrantor. Valid options are 'openssl', 'botan', 'none' or '' (auto-detect)"
)
set_property(
  CACHE ULTRANTOR_USE_TLS
  PROPERTY STRINGS
           ""
           openssl
           botan
           none
)

set(ULTRANTOR_MAJOR_VERSION 1)
set(ULTRANTOR_MINOR_VERSION 5)
set(ULTRANTOR_PATCH_VERSION 29)
set(ULTRANTOR_VERSION ${ULTRANTOR_MAJOR_VERSION}.${ULTRANTOR_MINOR_VERSION}.${ULTRANTOR_PATCH_VERSION})

set(DEF_INSTALL_ULTRANTOR_CMAKE_DIR ${CMAKE_INSTALL_LIBDIR}/cmake/Ultrantor)
set(INSTALL_ULTRANTOR_CMAKE_DIR
    ${DEF_INSTALL_ULTRANTOR_CMAKE_DIR}
    CACHE PATH "Installation directory for cmake files"
)

add_library(ultrantor)
if(BUILD_SHARED_LIBS)
  list(
    FIND
    CMAKE_PLATFORM_IMPLICIT_LINK_DIRECTORIES
    "${CMAKE_INSTALL_PREFIX}/${INSTALL_LIB_DIR}"
    isSystemDir
  )
  if("${isSystemDir}" STREQUAL "-1")
    set(CMAKE_INSTALL_RPATH "${CMAKE_INSTALL_PREFIX}/${INSTALL_LIB_DIR}")
  endif("${isSystemDir}" STREQUAL "-1")
  set_target_properties(
    ultrantor
    PROPERTIES VERSION
               ${ULTRANTOR_VERSION}
               SOVERSION
               ${ULTRANTOR_MAJOR_VERSION}
  )
  if(CMAKE_CXX_COMPILER_ID MATCHES MSVC)
    target_compile_options(ultrantor PUBLIC /wd4251 /wd4275)
  endif()
endif(BUILD_SHARED_LIBS)
if(MSVC AND MSVC_VERSION GREATER_EQUAL 1914)
  add_compile_options(/Zc:__cplusplus)
endif(MSVC AND MSVC_VERSION GREATER_EQUAL 1914)

drogon_apply_strict_warnings(ultrantor)

if(${CMAKE_SYSTEM_NAME} STREQUAL "Haiku")
  target_link_libraries(ultrantor PRIVATE network)
endif()

include(GenerateExportHeader)
file(MAKE_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/ultrantor/exports/ultrantor)
generate_export_header(ultrantor EXPORT_FILE_NAME ${CMAKE_CURRENT_BINARY_DIR}/ultrantor/exports/ultrantor/exports.h)
target_include_directories(
  ultrantor
  PUBLIC $<BUILD_INTERFACE:${ULTRANTOR_DIR}> $<INSTALL_INTERFACE:${INSTALL_INCLUDE_DIR}>
         $<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}/ultrantor/exports>
  PRIVATE ${ULTRANTOR_DIR}
          ${ULTRANTOR_DIR}/ultrantor/utils
          ${ULTRANTOR_DIR}/ultrantor/net
          ${ULTRANTOR_DIR}/ultrantor/net/inner
)

if(MINGW)
  target_compile_definitions(ultrantor PUBLIC -D_WIN32_WINNT=0x0601)
endif(MINGW)

set(ULTRANTOR_SOURCES
    ${ULTRANTOR_DIR}/ultrantor/utils/AsyncFileLogger.cc
    ${ULTRANTOR_DIR}/ultrantor/utils/ConcurrentTaskQueue.cc
    ${ULTRANTOR_DIR}/ultrantor/utils/Date.cc
    ${ULTRANTOR_DIR}/ultrantor/utils/LogStream.cc
    ${ULTRANTOR_DIR}/ultrantor/utils/Logger.cc
    ${ULTRANTOR_DIR}/ultrantor/utils/MsgBuffer.cc
    ${ULTRANTOR_DIR}/ultrantor/utils/SerialTaskQueue.cc
    ${ULTRANTOR_DIR}/ultrantor/utils/TimingWheel.cc
    ${ULTRANTOR_DIR}/ultrantor/utils/Utilities.cc
    ${ULTRANTOR_DIR}/ultrantor/net/EventLoop.cc
    ${ULTRANTOR_DIR}/ultrantor/net/EventLoopThread.cc
    ${ULTRANTOR_DIR}/ultrantor/net/EventLoopThreadPool.cc
    ${ULTRANTOR_DIR}/ultrantor/net/InetAddress.cc
    ${ULTRANTOR_DIR}/ultrantor/net/TcpClient.cc
    ${ULTRANTOR_DIR}/ultrantor/net/TcpServer.cc
    ${ULTRANTOR_DIR}/ultrantor/net/Channel.cc
    ${ULTRANTOR_DIR}/ultrantor/net/TcpConnection.cc
    ${ULTRANTOR_DIR}/ultrantor/net/inner/Acceptor.cc
    ${ULTRANTOR_DIR}/ultrantor/net/inner/Connector.cc
    ${ULTRANTOR_DIR}/ultrantor/net/inner/Poller.cc
    ${ULTRANTOR_DIR}/ultrantor/net/inner/Socket.cc
    ${ULTRANTOR_DIR}/ultrantor/net/inner/MemBufferNode.cc
    ${ULTRANTOR_DIR}/ultrantor/net/inner/StreamBufferNode.cc
    ${ULTRANTOR_DIR}/ultrantor/net/inner/AsyncStreamBufferNode.cc
    ${ULTRANTOR_DIR}/ultrantor/net/inner/TcpConnectionImpl.cc
    ${ULTRANTOR_DIR}/ultrantor/net/inner/Timer.cc
    ${ULTRANTOR_DIR}/ultrantor/net/inner/TimerQueue.cc
    ${ULTRANTOR_DIR}/ultrantor/net/inner/poller/EpollPoller.cc
    ${ULTRANTOR_DIR}/ultrantor/net/inner/poller/PollPoller.cc
    ${ULTRANTOR_DIR}/ultrantor/net/inner/poller/KqueuePoller.cc
    ${ULTRANTOR_DIR}/ultrantor/http/HttpParser.cc
    ${ULTRANTOR_DIR}/ultrantor/http/HttpServer.cc
    ${ULTRANTOR_DIR}/ultrantor/http/HttpClient.cc
    ${ULTRANTOR_DIR}/ultrantor/websocket/WebSocketCodec.cc
)
set(ultrantor_private_headers
    ${ULTRANTOR_DIR}/ultrantor/net/inner/Acceptor.h
    ${ULTRANTOR_DIR}/ultrantor/net/inner/Connector.h
    ${ULTRANTOR_DIR}/ultrantor/net/inner/Poller.h
    ${ULTRANTOR_DIR}/ultrantor/net/inner/Socket.h
    ${ULTRANTOR_DIR}/ultrantor/net/inner/TcpConnectionImpl.h
    ${ULTRANTOR_DIR}/ultrantor/net/inner/Timer.h
    ${ULTRANTOR_DIR}/ultrantor/net/inner/TimerQueue.h
    ${ULTRANTOR_DIR}/ultrantor/net/inner/poller/EpollPoller.h
    ${ULTRANTOR_DIR}/ultrantor/net/inner/poller/PollPoller.h
    ${ULTRANTOR_DIR}/ultrantor/net/inner/poller/KqueuePoller.h
)
if(NOT WIN32)
    set(ULTRANTOR_SOURCES ${ULTRANTOR_SOURCES} ${ULTRANTOR_DIR}/ultrantor/net/inner/FileBufferNodeUnix.cc)
else()
    # FileBufferNodeUnix.cc is POSIX-only (unistd.h/fcntl.h/sendfile). On
    # Windows the wchar_t newFileBufferNode overload declared in
    # BufferNode.h still has no definition in-tree, so TcpConnectionImpl's
    # Windows sendFile() path will not link until a Windows FileBufferNode
    # (overlapped I/O) is added. Surface that gap loudly at configure time.
    message(WARNING "WIN32: excluding FileBufferNodeUnix.cc; BufferNode::newFileBufferNode has no Windows definition yet and sendFile() will fail to link")
endif()
if(DROGON_USE_IO_URING)
    if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
        message(WARNING "DROGON_USE_IO_URING requires Linux (got ${CMAKE_SYSTEM_NAME}); disabling the io_uring poller")
        set(DROGON_USE_IO_URING OFF)
    else()
        set(_drogon_uring_target "")
        find_package(PkgConfig QUIET)
        if(PkgConfig_FOUND)
            pkg_check_modules(URING IMPORTED_TARGET liburing)
            if(URING_FOUND)
                set(_drogon_uring_usable OFF)
                foreach(_drogon_uring_dir IN LISTS URING_INCLUDE_DIRS)
                    if(EXISTS "${_drogon_uring_dir}/liburing.h")
                        set(_drogon_uring_usable ON)
                    endif()
                endforeach()
                if(_drogon_uring_usable)
                    set(_drogon_uring_target PkgConfig::URING)
                endif()
            endif()
        endif()
        if(NOT _drogon_uring_target)
            find_library(DROGON_URING_LIBRARY NAMES uring)
            find_path(DROGON_URING_INCLUDE_DIR NAMES liburing.h)
            if(DROGON_URING_LIBRARY AND DROGON_URING_INCLUDE_DIR)
                add_library(drogon_uring_lib UNKNOWN IMPORTED)
                set_target_properties(drogon_uring_lib PROPERTIES
                    IMPORTED_LOCATION "${DROGON_URING_LIBRARY}"
                    INTERFACE_INCLUDE_DIRECTORIES "${DROGON_URING_INCLUDE_DIR}")
                set(_drogon_uring_target drogon_uring_lib)
            endif()
        endif()
        if(_drogon_uring_target AND EXISTS ${ULTRANTOR_DIR}/ultrantor/net/inner/poller/IoUringPoller.cc)
            target_compile_definitions(ultrantor PRIVATE ULTRANTOR_USE_IO_URING)
            target_link_libraries(ultrantor PRIVATE ${_drogon_uring_target})
            set(ULTRANTOR_SOURCES ${ULTRANTOR_SOURCES} ${ULTRANTOR_DIR}/ultrantor/net/inner/poller/IoUringPoller.cc)
            if(EXISTS ${ULTRANTOR_DIR}/ultrantor/net/inner/poller/IoUringPoller.h)
                set(ultrantor_private_headers ${ultrantor_private_headers} ${ULTRANTOR_DIR}/ultrantor/net/inner/poller/IoUringPoller.h)
            endif()
            message(STATUS "io_uring poller enabled (liburing via ${_drogon_uring_target})")
        else()
            message(WARNING "DROGON_USE_IO_URING requested but liburing and/or IoUringPoller sources were not found; disabling the io_uring poller")
            set(DROGON_USE_IO_URING OFF)
        endif()
        unset(_drogon_uring_target)
    endif()
endif()
if(DROGON_USE_HTTP3)
    if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
        message(WARNING "DROGON_USE_HTTP3 requires Linux (got ${CMAKE_SYSTEM_NAME}); disabling HTTP/3")
        set(DROGON_USE_HTTP3 OFF)
    else()
        find_library(DROGON_NGTCP2_LIBRARY NAMES ngtcp2)
        find_path(DROGON_NGTCP2_INCLUDE_DIR NAMES ngtcp2/ngtcp2.h)
        find_library(DROGON_NGHTTP3_LIBRARY NAMES nghttp3)
        find_path(DROGON_NGHTTP3_INCLUDE_DIR NAMES nghttp3/nghttp3.h)
        find_library(DROGON_NGTCP2_CRYPTO_GNUTLS_LIBRARY NAMES ngtcp2_crypto_gnutls)
        find_library(DROGON_GNUTLS_LIBRARY NAMES gnutls)
        find_path(DROGON_GNUTLS_INCLUDE_DIR NAMES gnutls/gnutls.h)
        if(DROGON_NGTCP2_LIBRARY AND DROGON_NGTCP2_INCLUDE_DIR AND
           DROGON_NGHTTP3_LIBRARY AND DROGON_NGHTTP3_INCLUDE_DIR AND
           DROGON_NGTCP2_CRYPTO_GNUTLS_LIBRARY AND DROGON_GNUTLS_LIBRARY AND
           DROGON_GNUTLS_INCLUDE_DIR AND
           EXISTS ${PROJECT_SOURCE_DIR}/lib/src/http3/Http3Server.cc)
            target_compile_definitions(${PROJECT_NAME} PUBLIC USE_HTTP3)
            target_include_directories(${PROJECT_NAME} PRIVATE
                ${DROGON_NGTCP2_INCLUDE_DIR}
                ${DROGON_NGHTTP3_INCLUDE_DIR}
                ${DROGON_GNUTLS_INCLUDE_DIR})
            target_link_libraries(${PROJECT_NAME} PRIVATE
                ${DROGON_NGTCP2_LIBRARY}
                ${DROGON_NGHTTP3_LIBRARY}
                ${DROGON_NGTCP2_CRYPTO_GNUTLS_LIBRARY}
                ${DROGON_GNUTLS_LIBRARY})
            target_sources(${PROJECT_NAME} PRIVATE
                ${PROJECT_SOURCE_DIR}/lib/src/http3/Http3Server.cc
                ${PROJECT_SOURCE_DIR}/lib/src/http3/Http3Client.cc)
            install(FILES ${PROJECT_SOURCE_DIR}/lib/src/http3/Http3Server.h
                            ${PROJECT_SOURCE_DIR}/lib/src/http3/Http3Client.h
                    DESTINATION ${INSTALL_INCLUDE_DIR}/drogon/http3 OPTIONAL)
            message(STATUS "HTTP/3 enabled (ngtcp2 + nghttp3 + ngtcp2_crypto_gnutls found)")
        else()
            message(WARNING "DROGON_USE_HTTP3 requested but ngtcp2/nghttp3/ngtcp2_crypto_gnutls were not found; disabling HTTP/3")
            set(DROGON_USE_HTTP3 OFF)
        endif()
    endif()
endif()
# === Ultrantor wire-engine consolidation: HTTP/2 + HTTP/3 (AG4 handoff) ===
# End state: ultrantor is the sole networking engine (transport + HTTP/1.1 +
# WebSocket + HTTP/2 + HTTP/3 wire protocols); drogon keeps only the
# framework/API bindings. Until AG4 lands the engine sources under
# ultrantor/ultrantor/http2|http3/, the blocks below stay inert and drogon
# keeps building its bindings from lib/src/http2|http3 (see the
# NGHTTP2_FOUND / DROGON_USE_HTTP3 blocks). When AG4's files appear, the
# engines compile into the ultrantor target automatically (file(GLOB) picks
# up whatever file split AG4 chooses); AG3/AG4 must then remove the drogon
# bindings from DROGON_SOURCES and re-point them at the ultrantor engines —
# until then both sides would define the same engine symbols.
# TODO(AG4): verify header names below once the engine headers land; the
# EXISTS globs self-adjust, but the install lists are derived from the globs.
if(DROGON_USE_HTTP3 AND NOT CMAKE_SYSTEM_NAME STREQUAL "Linux"
   AND EXISTS ${ULTRANTOR_DIR}/ultrantor/http3)
    message(WARNING "Ultrantor HTTP/3 engine requires Linux; skipping it (DROGON_USE_HTTP3 engine discovery above already disabled HTTP/3 when deps are missing)")
endif()
# HTTP/2 engine: active only when libnghttp2 was found (same condition that
# currently links it into Drogon) AND AG4's sources exist.
if(EXISTS ${ULTRANTOR_DIR}/ultrantor/http2)
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND AND NOT NGHTTP2_FOUND)
        pkg_check_modules(NGHTTP2 IMPORTED_TARGET libnghttp2)
    endif()
    if(NGHTTP2_FOUND)
        file(GLOB _ultrantor_http2_sources CONFIGURE_DEPENDS
             ${ULTRANTOR_DIR}/ultrantor/http2/*.cc
             ${ULTRANTOR_DIR}/ultrantor/http2/*.cpp)
        file(GLOB _ultrantor_http2_headers CONFIGURE_DEPENDS
             ${ULTRANTOR_DIR}/ultrantor/http2/*.h
             ${ULTRANTOR_DIR}/ultrantor/http2/*.hpp)
        if(_ultrantor_http2_sources)
            target_sources(ultrantor PRIVATE ${_ultrantor_http2_sources})
            target_compile_definitions(ultrantor PRIVATE USE_HTTP2)
            target_link_libraries(ultrantor PRIVATE PkgConfig::NGHTTP2)
            set(ultrantor_public_http2_headers ${_ultrantor_http2_headers})
            message(STATUS "Ultrantor HTTP/2 engine enabled (AG4 sources under ultrantor/http2/)")
        endif()
        unset(_ultrantor_http2_sources)
        unset(_ultrantor_http2_headers)
    else()
        message(STATUS "Ultrantor HTTP/2 engine sources present but libnghttp2 not found; skipping the engine (install libnghttp2-dev to enable)")
    endif()
endif()
# HTTP/3 engine: active only when DROGON_USE_HTTP3 stayed ON (the discovery
# block above already verified ngtcp2/nghttp3/gnutls and turned it OFF on
# failure) AND AG4's sources exist. Reuses the discovered variables; links
# them PRIVATE into ultrantor, mirroring today's drogon-side linkage.
if(DROGON_USE_HTTP3 AND CMAKE_SYSTEM_NAME STREQUAL "Linux"
   AND EXISTS ${ULTRANTOR_DIR}/ultrantor/http3)
    file(GLOB _ultrantor_http3_sources CONFIGURE_DEPENDS
         ${ULTRANTOR_DIR}/ultrantor/http3/*.cc
         ${ULTRANTOR_DIR}/ultrantor/http3/*.cpp)
    file(GLOB _ultrantor_http3_headers CONFIGURE_DEPENDS
         ${ULTRANTOR_DIR}/ultrantor/http3/*.h
         ${ULTRANTOR_DIR}/ultrantor/http3/*.hpp)
    if(_ultrantor_http3_sources)
        target_sources(ultrantor PRIVATE ${_ultrantor_http3_sources})
        target_compile_definitions(ultrantor PRIVATE USE_HTTP3)
        target_link_libraries(ultrantor PRIVATE
            ${DROGON_NGTCP2_LIBRARY}
            ${DROGON_NGHTTP3_LIBRARY}
            ${DROGON_NGTCP2_CRYPTO_GNUTLS_LIBRARY}
            ${DROGON_GNUTLS_LIBRARY})
        target_include_directories(ultrantor PRIVATE
            ${DROGON_NGTCP2_INCLUDE_DIR}
            ${DROGON_NGHTTP3_INCLUDE_DIR}
            ${DROGON_GNUTLS_INCLUDE_DIR})
        set(ultrantor_public_http3_headers ${_ultrantor_http3_headers})
        message(STATUS "Ultrantor HTTP/3 engine enabled (AG4 sources under ultrantor/http3/)")
    endif()
    unset(_ultrantor_http3_sources)
    unset(_ultrantor_http3_headers)
endif()
if(DROGON_USE_FFMPEG AND DROGON_BUILD_MEDIA)
    find_path(DROGON_AVFORMAT_INCLUDE_DIR NAMES libavformat/avformat.h)
    find_library(DROGON_AVFORMAT_LIBRARY NAMES avformat)
    find_library(DROGON_AVCODEC_LIBRARY NAMES avcodec)
    find_library(DROGON_AVUTIL_LIBRARY NAMES avutil)
    if(DROGON_AVFORMAT_INCLUDE_DIR AND DROGON_AVFORMAT_LIBRARY AND
       DROGON_AVCODEC_LIBRARY AND DROGON_AVUTIL_LIBRARY)
        target_compile_definitions(${PROJECT_NAME} PUBLIC DROGON_ENABLE_FFMPEG=1)
        target_include_directories(${PROJECT_NAME} PUBLIC ${DROGON_AVFORMAT_INCLUDE_DIR})
        target_link_libraries(${PROJECT_NAME} PRIVATE
            ${DROGON_AVFORMAT_LIBRARY}
            ${DROGON_AVCODEC_LIBRARY}
            ${DROGON_AVUTIL_LIBRARY})
        message(STATUS "FFmpeg hooks enabled (libavformat/libavcodec/libavutil found)")
    else()
        message(WARNING "DROGON_USE_FFMPEG requested but FFmpeg libraries were not found; disabling FFmpeg hooks")
        set(DROGON_USE_FFMPEG OFF)
    endif()
endif()

if(DROGON_USE_SRT AND DROGON_BUILD_MEDIA)
    find_path(DROGON_SRT_INCLUDE_DIR NAMES srt/srt.h)
    find_library(DROGON_SRT_LIBRARY NAMES srt)
    if(DROGON_SRT_INCLUDE_DIR AND DROGON_SRT_LIBRARY)
        target_compile_definitions(${PROJECT_NAME} PUBLIC DROGON_ENABLE_SRT=1)
        target_include_directories(${PROJECT_NAME} PUBLIC ${DROGON_SRT_INCLUDE_DIR})
        target_link_libraries(${PROJECT_NAME} PRIVATE ${DROGON_SRT_LIBRARY})
        message(STATUS "SRT hooks enabled (libsrt found)")
    else()
        message(WARNING "DROGON_USE_SRT requested but libsrt was not found; disabling SRT hooks")
        set(DROGON_USE_SRT OFF)
    endif()
endif()

if(DROGON_USE_WASMTIME)
    find_path(DROGON_WASMTIME_INCLUDE_DIR NAMES wasmtime.h
              HINTS ${DROGON_WASMTIME_PREFIX} PATH_SUFFIXES include)
    find_library(DROGON_WASMTIME_LIBRARY NAMES wasmtime
                 HINTS ${DROGON_WASMTIME_PREFIX} PATH_SUFFIXES lib lib64)
    if(DROGON_WASMTIME_INCLUDE_DIR AND DROGON_WASMTIME_LIBRARY AND
       EXISTS ${PROJECT_SOURCE_DIR}/lib/src/wasm/WasmRuntime.cc)
        target_compile_definitions(${PROJECT_NAME} PUBLIC DROGON_WASM_WITH_WASMTIME=1)
        target_include_directories(${PROJECT_NAME} PRIVATE ${DROGON_WASMTIME_INCLUDE_DIR})
        target_link_libraries(${PROJECT_NAME} PRIVATE ${DROGON_WASMTIME_LIBRARY})
        message(STATUS "Wasmtime wasm runtime enabled (libwasmtime found)")
    else()
        message(WARNING "DROGON_USE_WASMTIME requested but wasmtime.h/libwasmtime were not found; disabling the Wasmtime wasm runtime")
        set(DROGON_USE_WASMTIME OFF)
    endif()
endif()

set(VALID_TLS_PROVIDERS "openssl" "botan" "none")
list(
  FIND
  VALID_TLS_PROVIDERS
  "${ULTRANTOR_USE_TLS}"
  PREFERED_TLS_IDX
)
if(PREFERED_TLS_IDX EQUAL -1
   AND NOT
       ULTRANTOR_USE_TLS
       STREQUAL
       ""
)
  message(FATAL_ERROR "Invalid TLS provider: ${ULTRANTOR_USE_TLS}\n" "Valid TLS providers are: ${VALID_TLS_PROVIDERS}")
endif()

set(ULTRANTOR_TLS_PROVIDER "None")
if(ULTRANTOR_USE_TLS STREQUAL "openssl" OR ULTRANTOR_USE_TLS STREQUAL "")
  find_package(OpenSSL)
  if(OpenSSL_FOUND)
    target_link_libraries(ultrantor PRIVATE OpenSSL::SSL OpenSSL::Crypto)
    target_compile_definitions(ultrantor PRIVATE USE_OPENSSL)
    set(ULTRANTOR_TLS_PROVIDER "OpenSSL")

    set(ULTRANTOR_SOURCES ${ULTRANTOR_SOURCES} ${ULTRANTOR_DIR}/ultrantor/net/inner/tlsprovider/OpenSSLProvider.cc
                        ${ULTRANTOR_DIR}/ultrantor/utils/crypto/openssl.cc
    )
  elseif(ULTRANTOR_USE_TLS STREQUAL "openssl")
    message(FATAL_ERROR "Requested OpenSSL TLS provider but OpenSSL was not found")
  endif()
endif()

if(ULTRANTOR_TLS_PROVIDER STREQUAL "None" AND (ULTRANTOR_USE_TLS STREQUAL "botan" OR ULTRANTOR_USE_TLS STREQUAL ""))
  # ---- FindBotan (formerly networking/cmake_modules/FindBotan.cmake) ----
  function(find_botan_pkgconfig package_name botan_ver)
    if(TARGET Botan::Botan)
      return()
    endif()
    pkg_check_modules(
      Botan
      QUIET
      IMPORTED_TARGET
      ${package_name}
    )
    if(TARGET PkgConfig::Botan)
      add_library(Botan::Botan ALIAS PkgConfig::Botan)
      if(botan_ver EQUAL 3)
        target_compile_features(PkgConfig::Botan INTERFACE cxx_std_20)
      endif()
    endif()
  endfunction()
  function(find_botan_search package_name botan_ver)
    if(TARGET Botan::Botan)
      return()
    endif()
    find_path(
      Botan_INCLUDE_DIRS
      NAMES botan/botan.h
      PATH_SUFFIXES ${package_name}
      DOC "The Botan include directory"
    )
    find_library(
      Botan_LIBRARIES
      NAMES botan ${package_name}
      DOC "The Botan library"
    )
    mark_as_advanced(Botan_INCLUDE_DIRS Botan_LIBRARIES)
    add_library(Botan::Botan IMPORTED UNKNOWN)
    set_target_properties(
      Botan::Botan
      PROPERTIES
      IMPORTED_LOCATION "${Botan_LIBRARIES}"
      INTERFACE_INCLUDE_DIRECTORIES "${Botan_INCLUDE_DIRS}"
    )
    if(botan_ver EQUAL 3)
      target_compile_features(Botan::Botan INTERFACE cxx_std_20)
    endif()
    if(WIN32)
      target_compile_definitions(Botan::Botan INTERFACE -DNOMINMAX=1)
    endif()
  endfunction()
  find_package(PkgConfig)
  if(NOT WIN32 AND PKG_CONFIG_FOUND)
    find_botan_pkgconfig(botan-3 3)
  endif()
  if(NOT TARGET Botan::Botan)
    find_botan_search(botan-3 3)
  endif()
  find_package_handle_standard_args(Botan REQUIRED_VARS Botan_LIBRARIES Botan_INCLUDE_DIRS)
  if(Botan_FOUND)
    target_compile_definitions(ultrantor PRIVATE USE_BOTAN)
    target_link_libraries(ultrantor PRIVATE Botan::Botan)
    if(CMAKE_CXX_COMPILER_ID MATCHES Clang|GNU)
      target_compile_options(ultrantor PRIVATE -Wno-deprecated)
    endif()
    set(ULTRANTOR_TLS_PROVIDER "Botan")

    set(ULTRANTOR_SOURCES ${ULTRANTOR_SOURCES} ${ULTRANTOR_DIR}/ultrantor/net/inner/tlsprovider/BotanTLSProvider.cc
                        ${ULTRANTOR_DIR}/ultrantor/utils/crypto/botan.cc
    )
  elseif(ULTRANTOR_USE_TLS STREQUAL "botan")
    message(FATAL_ERROR "Requested Botan TLS provider but Botan was not found")
  endif()
endif()
set(ULTRANTOR_SOURCES
    ${ULTRANTOR_SOURCES}
    ${ULTRANTOR_DIR}/ultrantor/utils/crypto/blake3.cc
)
set(ultrantor_private_headers
    ${ultrantor_private_headers}
    ${ULTRANTOR_DIR}/ultrantor/utils/crypto/blake3.h
)

if(ULTRANTOR_TLS_PROVIDER STREQUAL "None")
  set(ULTRANTOR_SOURCES
      ${ULTRANTOR_SOURCES}
      ${ULTRANTOR_DIR}/ultrantor/utils/crypto/sha3.cc
      ${ULTRANTOR_DIR}/ultrantor/utils/crypto/md5.cc
      ${ULTRANTOR_DIR}/ultrantor/utils/crypto/sha1.cc
      ${ULTRANTOR_DIR}/ultrantor/utils/crypto/sha256.cc
      ${ULTRANTOR_DIR}/ultrantor/utils/crypto/blake2.cc
  )
  set(ultrantor_private_headers
      ${ultrantor_private_headers}
      ${ULTRANTOR_DIR}/ultrantor/utils/crypto/sha3.h
      ${ULTRANTOR_DIR}/ultrantor/utils/crypto/md5.h
      ${ULTRANTOR_DIR}/ultrantor/utils/crypto/sha1.h
      ${ULTRANTOR_DIR}/ultrantor/utils/crypto/sha256.h
  )
endif()

message(STATUS "Ultrantor using SSL library: ${ULTRANTOR_TLS_PROVIDER}")
target_compile_definitions(ultrantor PRIVATE ULTRANTOR_TLS_PROVIDER=${ULTRANTOR_TLS_PROVIDER})

set(HAVE_SPDLOG NO)
if(USE_SPDLOG)
  find_package(spdlog CONFIG)
  if(spdlog_FOUND)
    message(STATUS "spdlog found!")
    set(HAVE_SPDLOG TRUE)
  endif(spdlog_FOUND)
endif(USE_SPDLOG)
if(HAVE_SPDLOG)
  target_link_libraries(ultrantor PUBLIC spdlog::spdlog_header_only)
  target_compile_definitions(ultrantor PUBLIC ULTRANTOR_SPDLOG_SUPPORT SPDLOG_FMT_EXTERNAL_HO FMT_HEADER_ONLY)
endif(HAVE_SPDLOG)

set(HAVE_C-ARES NO)
if(BUILD_C-ARES)
  # ---- Findc-ares (formerly networking/cmake_modules/Findc-ares.cmake) ----
  find_path(C-ARES_INCLUDE_DIRS ares.h)
  find_library(C-ARES_LIBRARIES NAMES cares)
  if(C-ARES_INCLUDE_DIRS AND C-ARES_LIBRARIES)
    add_library(c-ares_lib INTERFACE IMPORTED)
    set_target_properties(
      c-ares_lib
      PROPERTIES
      INTERFACE_INCLUDE_DIRECTORIES "${C-ARES_INCLUDE_DIRS}" INTERFACE_LINK_LIBRARIES "${C-ARES_LIBRARIES}"
    )
  endif()
  find_package_handle_standard_args(
    c-ares
    DEFAULT_MSG
    C-ARES_INCLUDE_DIRS
    C-ARES_LIBRARIES
  )
  mark_as_advanced(C-ARES_INCLUDE_DIRS C-ARES_LIBRARIES)
  if(c-ares_FOUND)
    message(STATUS "c-ares found!")
    set(HAVE_C-ARES TRUE)
  endif()
endif()

if(HAVE_C-ARES)
  if(NOT BUILD_SHARED_LIBS)
    target_compile_definitions(ultrantor PRIVATE CARES_STATICLIB)
  endif()
  target_link_libraries(ultrantor PRIVATE c-ares_lib)
  set(ULTRANTOR_SOURCES ${ULTRANTOR_SOURCES} ${ULTRANTOR_DIR}/ultrantor/net/inner/AresResolver.cc)
  set(ultrantor_private_headers ${ultrantor_private_headers} ${ULTRANTOR_DIR}/ultrantor/net/inner/AresResolver.h)
  if(APPLE)
    target_link_libraries(ultrantor PRIVATE resolv)
  elseif(WIN32)
    target_link_libraries(ultrantor PRIVATE iphlpapi)
  endif()
else()
  set(ULTRANTOR_SOURCES ${ULTRANTOR_SOURCES} ${ULTRANTOR_DIR}/ultrantor/net/inner/NormalResolver.cc)
  set(ultrantor_private_headers ${ultrantor_private_headers} ${ULTRANTOR_DIR}/ultrantor/net/inner/NormalResolver.h)
endif()

find_package(Threads)
target_link_libraries(ultrantor PUBLIC Threads::Threads)
if(WIN32)
  target_link_libraries(ultrantor PRIVATE ws2_32 rpcrt4)
  if(OpenSSL_FOUND)
    target_link_libraries(ultrantor PRIVATE crypt32 secur32)
  endif(OpenSSL_FOUND)
elseif(NOT ANDROID)
  target_link_libraries(ultrantor PRIVATE pthread $<$<PLATFORM_ID:SunOS>:socket>)
endif(WIN32)

file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/test_atomic.cpp "#include <atomic>\n"
                                               "int main() { std::atomic<int64_t> i(0); i++; return 0; }\n"
)
try_compile(ATOMIC_WITHOUT_LINKING ${CMAKE_CURRENT_BINARY_DIR} ${CMAKE_CURRENT_BINARY_DIR}/test_atomic.cpp)
if(NOT ATOMIC_WITHOUT_LINKING)
  target_link_libraries(ultrantor PUBLIC atomic)
endif()
file(REMOVE ${CMAKE_CURRENT_BINARY_DIR}/test_atomic.cpp)
set_target_properties(ultrantor PROPERTIES CXX_STANDARD ${DROGON_CXX_STANDARD})
set_target_properties(ultrantor PROPERTIES CXX_STANDARD_REQUIRED ON)
set_target_properties(ultrantor PROPERTIES CXX_EXTENSIONS ON)
set_target_properties(ultrantor PROPERTIES EXPORT_NAME Ultrantor)

set(ultrantor_public_net_headers
    ${ULTRANTOR_DIR}/ultrantor/net/EventLoop.h
    ${ULTRANTOR_DIR}/ultrantor/net/EventLoopThread.h
    ${ULTRANTOR_DIR}/ultrantor/net/EventLoopThreadPool.h
    ${ULTRANTOR_DIR}/ultrantor/net/InetAddress.h
    ${ULTRANTOR_DIR}/ultrantor/net/TcpClient.h
    ${ULTRANTOR_DIR}/ultrantor/net/TcpConnection.h
    ${ULTRANTOR_DIR}/ultrantor/net/TcpServer.h
    ${ULTRANTOR_DIR}/ultrantor/net/AsyncStream.h
    ${ULTRANTOR_DIR}/ultrantor/net/callbacks.h
    ${ULTRANTOR_DIR}/ultrantor/net/Resolver.h
    ${ULTRANTOR_DIR}/ultrantor/net/Channel.h
    ${ULTRANTOR_DIR}/ultrantor/net/Certificate.h
    ${ULTRANTOR_DIR}/ultrantor/net/TLSPolicy.h
)

set(ultrantor_public_utils_headers
    ${ULTRANTOR_DIR}/ultrantor/utils/AsyncFileLogger.h
    ${ULTRANTOR_DIR}/ultrantor/utils/ConcurrentTaskQueue.h
    ${ULTRANTOR_DIR}/ultrantor/utils/Date.h
    ${ULTRANTOR_DIR}/ultrantor/utils/Funcs.h
    ${ULTRANTOR_DIR}/ultrantor/utils/BoundedWorkerPool.h
    ${ULTRANTOR_DIR}/ultrantor/utils/LockFreeQueue.h
    ${ULTRANTOR_DIR}/ultrantor/utils/NumaArena.h
    ${ULTRANTOR_DIR}/ultrantor/utils/LogStream.h
    ${ULTRANTOR_DIR}/ultrantor/utils/Logger.h
    ${ULTRANTOR_DIR}/ultrantor/utils/MsgBuffer.h
    ${ULTRANTOR_DIR}/ultrantor/utils/NonCopyable.h
    ${ULTRANTOR_DIR}/ultrantor/utils/ObjectPool.h
    ${ULTRANTOR_DIR}/ultrantor/utils/SerialTaskQueue.h
    ${ULTRANTOR_DIR}/ultrantor/utils/SlabAllocator.h
    ${ULTRANTOR_DIR}/ultrantor/utils/TaskQueue.h
    ${ULTRANTOR_DIR}/ultrantor/utils/TemporaryBuffer.h
    ${ULTRANTOR_DIR}/ultrantor/utils/ThreadAffinity.h
    ${ULTRANTOR_DIR}/ultrantor/utils/TimingWheel.h
    ${ULTRANTOR_DIR}/ultrantor/utils/Utilities.h
)

set(ultrantor_public_http_headers
    ${ULTRANTOR_DIR}/ultrantor/http/HttpClient.h
    ${ULTRANTOR_DIR}/ultrantor/http/HttpParser.h
    ${ULTRANTOR_DIR}/ultrantor/http/HttpServer.h
    ${ULTRANTOR_DIR}/ultrantor/http/RadixRouter.h
)

set(ultrantor_public_ws_headers
    ${ULTRANTOR_DIR}/ultrantor/websocket/WebSocketCodec.h
)

target_sources(
  ultrantor
  PRIVATE ${ULTRANTOR_SOURCES}
          ${CMAKE_CURRENT_BINARY_DIR}/ultrantor/exports/ultrantor/exports.h
          ${ultrantor_public_net_headers}
          ${ultrantor_public_utils_headers}
          ${ultrantor_public_http_headers}
          ${ultrantor_public_ws_headers}
          ${ultrantor_private_headers}
)

source_group(
  "Public API" FILES ${CMAKE_CURRENT_BINARY_DIR}/ultrantor/exports/ultrantor/exports.h ${ultrantor_public_net_headers}
                     ${ultrantor_public_utils_headers} ${ultrantor_public_http_headers}
                     ${ultrantor_public_ws_headers}
)

source_group("Private Headers" FILES ${ultrantor_private_headers})

install(
  TARGETS ultrantor
  EXPORT UltrantorTargets
  RUNTIME DESTINATION "${INSTALL_BIN_DIR}" COMPONENT bin
  ARCHIVE DESTINATION "${INSTALL_LIB_DIR}" COMPONENT lib
  LIBRARY DESTINATION "${INSTALL_LIB_DIR}" COMPONENT lib
)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/ultrantor/exports/ultrantor/exports.h DESTINATION ${INSTALL_INCLUDE_DIR}/ultrantor)
install(FILES ${ultrantor_public_net_headers} DESTINATION ${INSTALL_INCLUDE_DIR}/ultrantor/net)
install(FILES ${ultrantor_public_utils_headers} DESTINATION ${INSTALL_INCLUDE_DIR}/ultrantor/utils)
install(FILES ${ultrantor_public_http_headers} DESTINATION ${INSTALL_INCLUDE_DIR}/ultrantor/http)
install(FILES ${ultrantor_public_ws_headers} DESTINATION ${INSTALL_INCLUDE_DIR}/ultrantor/websocket)
# AG4 handoff: install the HTTP/2 + HTTP/3 wire-engine headers when the
# engines exist (lists are set by the guarded blocks above; empty — and
# therefore inert — until AG4 lands the sources).
if(ultrantor_public_http2_headers)
    install(FILES ${ultrantor_public_http2_headers} DESTINATION ${INSTALL_INCLUDE_DIR}/ultrantor/http2)
endif()
if(ultrantor_public_http3_headers)
    install(FILES ${ultrantor_public_http3_headers} DESTINATION ${INSTALL_INCLUDE_DIR}/ultrantor/http3)
endif()

include(CMakePackageConfigHelpers)
file(MAKE_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/ultrantor/CMakeFiles)
# The package config template lives inline here (single-file project); it is
# written to the build tree before configure_package_config_file consumes it.
file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/ultrantor/CMakeFiles/UltrantorConfig.cmake.in
[[
@PACKAGE_INIT@

include(CMakeFindDependencyMacro)
find_dependency(Threads)
# c-ares (formerly networking/cmake_modules/Findc-ares.cmake, now inline).
find_path(C-ARES_INCLUDE_DIRS ares.h)
find_library(C-ARES_LIBRARIES NAMES cares)
if(C-ARES_INCLUDE_DIRS AND C-ARES_LIBRARIES)
  add_library(c-ares_lib INTERFACE IMPORTED)
  set_target_properties(
    c-ares_lib
    PROPERTIES
    INTERFACE_INCLUDE_DIRECTORIES "${C-ARES_INCLUDE_DIRS}" INTERFACE_LINK_LIBRARIES "${C-ARES_LIBRARIES}"
  )
endif()
# ultrantor PRIVATE-links OpenSSL when it was the TLS provider at build time
# (exported as $<LINK_ONLY:OpenSSL::SSL OpenSSL::Crypto> for static builds);
# resolve those imported targets for consumers of this package.
if(@OpenSSL_FOUND@)
    find_dependency(OpenSSL REQUIRED)
endif()

include("${CMAKE_CURRENT_LIST_DIR}/UltrantorTargets.cmake")

check_required_components(Ultrantor)
]])
configure_package_config_file(
  ${CMAKE_CURRENT_BINARY_DIR}/ultrantor/CMakeFiles/UltrantorConfig.cmake.in ${CMAKE_CURRENT_BINARY_DIR}/ultrantor/CMakeFiles/UltrantorConfig.cmake
  INSTALL_DESTINATION ${INSTALL_ULTRANTOR_CMAKE_DIR}
)
write_basic_package_version_file(
  ${CMAKE_CURRENT_BINARY_DIR}/ultrantor/CMakeFiles/UltrantorConfigVersion.cmake
  VERSION ${ULTRANTOR_VERSION}
  COMPATIBILITY SameMajorVersion
)
install(
  FILES "${CMAKE_CURRENT_BINARY_DIR}/ultrantor/CMakeFiles/UltrantorConfig.cmake"
        "${CMAKE_CURRENT_BINARY_DIR}/ultrantor/CMakeFiles/UltrantorConfigVersion.cmake"
  DESTINATION "${INSTALL_ULTRANTOR_CMAKE_DIR}"
  COMPONENT dev
)
install(
  EXPORT UltrantorTargets
  DESTINATION "${INSTALL_ULTRANTOR_CMAKE_DIR}"
  NAMESPACE Ultrantor::
  COMPONENT dev
)

target_link_libraries(${PROJECT_NAME} PUBLIC ultrantor)
set(_drogon_flag_targets ${PROJECT_NAME} ultrantor)

if(DROGON_ENABLE_BLOCKING_DETECTOR)
    target_compile_definitions(${PROJECT_NAME} PUBLIC DROGON_ENABLE_BLOCKING_DETECTOR=1)
endif()

set(_drogon_sanitizer_flags "")
if(DROGON_SANITIZE_ASAN)
    list(APPEND _drogon_sanitizer_flags "address")
endif()
if(DROGON_SANITIZE_UBSAN)
    list(APPEND _drogon_sanitizer_flags "undefined")
endif()
if(DROGON_SANITIZE_TSAN AND _drogon_sanitizer_flags)
    message(FATAL_ERROR "DROGON_SANITIZE_TSAN cannot be combined with ASan or UBSan")
endif()
if(DROGON_SANITIZE_TSAN)
    set(_drogon_sanitizer_flags "thread")
endif()
if(_drogon_sanitizer_flags)
    if(MSVC)
        message(WARNING "Drogon sanitizer options use GCC/Clang -fsanitize flags and are ignored under MSVC")
    else()
        foreach(_san IN LISTS _drogon_sanitizer_flags)
            foreach(_drogon_flag_target IN LISTS _drogon_flag_targets)
                target_compile_options(${_drogon_flag_target} PUBLIC -fsanitize=${_san})
                target_link_options(${_drogon_flag_target} PUBLIC -fsanitize=${_san})
            endforeach()
        endforeach()
        string(REPLACE ";" "," _drogon_sanitizer_display "${_drogon_sanitizer_flags}")
        message(STATUS "Drogon sanitizer enabled: ${_drogon_sanitizer_display}")
    endif()
endif()
unset(_drogon_sanitizer_flags)

if(DROGON_HARDENED_BUILD)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        if(NOT CMAKE_BUILD_TYPE MATCHES "Release|RelWithDebInfo")
            message(WARNING "DROGON_HARDENED_BUILD enables _FORTIFY_SOURCE=3, which requires an optimized build (Release or RelWithDebInfo); current build type is '${CMAKE_BUILD_TYPE}'")
        endif()
        foreach(_drogon_flag_target IN LISTS _drogon_flag_targets)
            target_compile_options(${_drogon_flag_target} PRIVATE -fstack-protector-strong -D_FORTIFY_SOURCE=3 -fPIE -Wformat -Wformat-security)
            target_link_options(${_drogon_flag_target} PRIVATE -pie -Wl,-z,relro,-z,now)
        endforeach()
        message(STATUS "Drogon hardened build flags enabled")
    else()
        message(WARNING "DROGON_HARDENED_BUILD requires Linux with GNU/Clang; ignoring (system=${CMAKE_SYSTEM_NAME}, compiler=${CMAKE_CXX_COMPILER_ID})")
    endif()
endif()

if(DROGON_PERF_NATIVE)
    if(MSVC)
        message(WARNING "DROGON_PERF_NATIVE adds -march=native -O3 and is ignored under MSVC")
    else()
        foreach(_drogon_flag_target IN LISTS _drogon_flag_targets)
            target_compile_options(${_drogon_flag_target} PRIVATE -march=native -O3)
        endforeach()
        message(STATUS "DROGON_PERF_NATIVE enabled (-march=native -O3 privately); the default build remains portable")
    endif()
endif()

if(DROGON_PGO_GENERATE AND DROGON_PGO_USE)
    message(FATAL_ERROR "DROGON_PGO_GENERATE and DROGON_PGO_USE are mutually exclusive")
endif()
if(DROGON_PGO_GENERATE)
    if(MSVC)
        message(WARNING "DROGON_PGO_GENERATE is ignored under MSVC")
    else()
        foreach(_drogon_flag_target IN LISTS _drogon_flag_targets)
            target_compile_options(${_drogon_flag_target} PRIVATE -fprofile-generate=${DROGON_PGO_GENERATE})
            target_link_options(${_drogon_flag_target} PRIVATE -fprofile-generate=${DROGON_PGO_GENERATE})
        endforeach()
    endif()
endif()
if(DROGON_PGO_USE)
    if(MSVC)
        message(WARNING "DROGON_PGO_USE is ignored under MSVC")
    else()
        foreach(_drogon_flag_target IN LISTS _drogon_flag_targets)
            target_compile_options(${_drogon_flag_target} PRIVATE -fprofile-use=${DROGON_PGO_USE} -fprofile-correction)
            target_link_options(${_drogon_flag_target} PRIVATE -fprofile-use=${DROGON_PGO_USE})
        endforeach()
    endif()
endif()

if(DROGON_LTO)
    include(CheckIPOSupported)
    check_ipo_supported(RESULT _drogon_ipo_supported OUTPUT _drogon_ipo_error LANGUAGES CXX)
    if(_drogon_ipo_supported)
        if(CMAKE_CXX_COMPILER_ID MATCHES Clang)
            foreach(_drogon_flag_target IN LISTS _drogon_flag_targets)
                target_compile_options(${_drogon_flag_target} PRIVATE -flto=thin)
                target_link_options(${_drogon_flag_target} PRIVATE -flto=thin)
            endforeach()
            message(STATUS "Thin LTO enabled (Clang -flto=thin)")
        else()
            foreach(_drogon_flag_target IN LISTS _drogon_flag_targets)
                set_property(TARGET ${_drogon_flag_target} PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
            endforeach()
            message(STATUS "LTO enabled (INTERPROCEDURAL_OPTIMIZATION)")
        endif()
    else()
        message(WARNING "LTO requested (DROGON_LTO) but IPO is not supported: ${_drogon_ipo_error}; continuing without LTO")
    endif()
    unset(_drogon_ipo_supported)
    unset(_drogon_ipo_error)
endif()

if(DROGON_USE_MIMALLOC AND DROGON_USE_JEMALLOC)
    message(WARNING "Both DROGON_USE_MIMALLOC and DROGON_USE_JEMALLOC are enabled; linking mimalloc only")
    set(DROGON_USE_JEMALLOC OFF)
endif()
if(DROGON_USE_MIMALLOC)
    find_library(DROGON_MIMALLOC_LIBRARY NAMES mimalloc)
    if(DROGON_MIMALLOC_LIBRARY)
        target_link_libraries(${PROJECT_NAME} PRIVATE ${DROGON_MIMALLOC_LIBRARY})
        message(STATUS "mimalloc allocator linked: ${DROGON_MIMALLOC_LIBRARY}")
    else()
        message(WARNING "DROGON_USE_MIMALLOC requested but no mimalloc library was found; continuing with the system allocator")
    endif()
    unset(DROGON_MIMALLOC_LIBRARY)
endif()
if(DROGON_USE_JEMALLOC)
    find_library(DROGON_JEMALLOC_LIBRARY NAMES jemalloc)
    if(DROGON_JEMALLOC_LIBRARY)
        target_link_libraries(${PROJECT_NAME} PRIVATE ${DROGON_JEMALLOC_LIBRARY})
        message(STATUS "jemalloc allocator linked: ${DROGON_JEMALLOC_LIBRARY}")
    else()
        message(WARNING "DROGON_USE_JEMALLOC requested but no jemalloc library was found; continuing with the system allocator")
    endif()
    unset(DROGON_JEMALLOC_LIBRARY)
endif()
unset(_drogon_flag_targets)
unset(_drogon_flag_target)

if(${CMAKE_SYSTEM_NAME} STREQUAL "Haiku")
    target_link_libraries(${PROJECT_NAME} PRIVATE network)
elseif (NOT WIN32 AND NOT ${CMAKE_SYSTEM_NAME} STREQUAL "OpenBSD")
    target_link_libraries(${PROJECT_NAME} PRIVATE dl)
elseif (WIN32)
    target_link_libraries(${PROJECT_NAME} PRIVATE shlwapi ws2_32 iphlpapi)
endif ()

# ---- FindFilesystem (formerly cmake_modules/FindFilesystem.cmake) ----
if(NOT TARGET std::filesystem)
    include(CMakePushCheckState)
    include(CheckIncludeFileCXX)
    if(CMAKE_CROSSCOMPILING)
        include(CheckCXXSourceCompiles)
        macro(_cmcm_check_cxx_source code var)
            check_cxx_source_compiles("${code}" ${var})
        endmacro()
    else()
        include(CheckCXXSourceRuns)
        macro(_cmcm_check_cxx_source code var)
            check_cxx_source_runs("${code}" ${var})
        endmacro()
    endif()

    cmake_push_check_state()

    set(CMAKE_REQUIRED_QUIET ${Filesystem_FIND_QUIETLY})
    set(BACKUP_CXX_STANDARD "${CMAKE_CXX_STANDARD}")
    set(BACKUP_CXX_STANDARD_DEFINED FALSE)
    if(DEFINED CMAKE_CXX_STANDARD)
        set(BACKUP_CXX_STANDARD_DEFINED TRUE)
    endif()
    set(CMAKE_CXX_STANDARD 17)
    set(find_experimental TRUE)
    set(find_final TRUE)

    check_include_file_cxx("filesystem" _CXX_FILESYSTEM_HAVE_HEADER)
    mark_as_advanced(_CXX_FILESYSTEM_HAVE_HEADER)
    if(_CXX_FILESYSTEM_HAVE_HEADER)
        set(find_experimental FALSE)
    endif()

    if(find_experimental)
        check_include_file_cxx("experimental/filesystem" _CXX_FILESYSTEM_HAVE_EXPERIMENTAL_HEADER)
        mark_as_advanced(_CXX_FILESYSTEM_HAVE_EXPERIMENTAL_HEADER)
    else()
        set(_CXX_FILESYSTEM_HAVE_EXPERIMENTAL_HEADER FALSE)
    endif()

    if(_CXX_FILESYSTEM_HAVE_HEADER)
        set(_have_fs TRUE)
        set(_fs_header filesystem)
        set(_fs_namespace std::filesystem)
        set(_is_experimental FALSE)
    elseif(_CXX_FILESYSTEM_HAVE_EXPERIMENTAL_HEADER)
        set(_have_fs TRUE)
        set(_fs_header experimental/filesystem)
        set(_fs_namespace std::experimental::filesystem)
        set(_is_experimental TRUE)
    else()
        set(_have_fs FALSE)
    endif()

    set(CXX_FILESYSTEM_HAVE_FS ${_have_fs} CACHE BOOL "TRUE if we have the C++ filesystem headers")
    set(CXX_FILESYSTEM_HEADER ${_fs_header} CACHE STRING "The header that should be included to obtain the filesystem APIs")
    set(CXX_FILESYSTEM_NAMESPACE ${_fs_namespace} CACHE STRING "The C++ namespace that contains the filesystem APIs")
    set(CXX_FILESYSTEM_IS_EXPERIMENTAL ${_is_experimental} CACHE BOOL "TRUE if the C++ filesystem library is the experimental version")

    set(_found FALSE)

    if(CXX_FILESYSTEM_HAVE_FS)
        string(CONFIGURE [[
            #include <cstdio>
            #include <@CXX_FILESYSTEM_HEADER@>

            int main() {
                auto cwd = @CXX_FILESYSTEM_NAMESPACE@::current_path();
                printf("%s", cwd.generic_string().c_str());
                return EXIT_SUCCESS;
            }
        ]] code @ONLY)
        set(prev_req_flags ${CMAKE_REQUIRED_FLAGS})
        if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" OR CMAKE_CXX_COMPILER_ID STREQUAL "Clang"
            OR CMAKE_CXX_COMPILER_ID STREQUAL "AppleClang")
            set(CMAKE_REQUIRED_FLAGS ${prev_req_flags} -std=c++17)
        endif ()
        _cmcm_check_cxx_source("${code}" CXX_FILESYSTEM_NO_LINK_NEEDED)

        set(can_link ${CXX_FILESYSTEM_NO_LINK_NEEDED})

        if(NOT CXX_FILESYSTEM_NO_LINK_NEEDED)
            set(prev_libraries ${CMAKE_REQUIRED_LIBRARIES})
            set(CMAKE_REQUIRED_LIBRARIES ${prev_libraries} -lstdc++fs)
            _cmcm_check_cxx_source("${code}" CXX_FILESYSTEM_STDCPPFS_NEEDED)
            set(can_link ${CXX_FILESYSTEM_STDCPPFS_NEEDED})
            if(NOT CXX_FILESYSTEM_STDCPPFS_NEEDED)
                set(CMAKE_REQUIRED_LIBRARIES ${prev_libraries} -lc++fs)
                _cmcm_check_cxx_source("${code}" CXX_FILESYSTEM_CPPFS_NEEDED)
                set(can_link ${CXX_FILESYSTEM_CPPFS_NEEDED})
            endif()
        endif()

        if(can_link)
            add_library(std::filesystem INTERFACE IMPORTED)
            set_property(TARGET std::filesystem APPEND PROPERTY INTERFACE_COMPILE_FEATURES cxx_std_17)
            set(_found TRUE)

            if(CXX_FILESYSTEM_NO_LINK_NEEDED)
            elseif(CXX_FILESYSTEM_STDCPPFS_NEEDED)
                set_property(TARGET std::filesystem APPEND PROPERTY INTERFACE_LINK_LIBRARIES -lstdc++fs)
            elseif(CXX_FILESYSTEM_CPPFS_NEEDED)
                set_property(TARGET std::filesystem APPEND PROPERTY INTERFACE_LINK_LIBRARIES -lc++fs)
            endif()
        endif()
    endif()

    cmake_pop_check_state()

    set(Filesystem_FOUND ${_found} CACHE BOOL "TRUE if we can run a program using std::filesystem" FORCE)

    if(BACKUP_CXX_STANDARD_DEFINED)
        set(CMAKE_CXX_STANDARD "${BACKUP_CXX_STANDARD}")
    else()
        unset(CMAKE_CXX_STANDARD)
    endif()
endif()

if(CXX_FILESYSTEM_HAVE_FS)
    message(STATUS "Found std::filesystem")
else ()
    message(FATAL_ERROR "Not found std::filesystem, please use a newer compiler")
endif()

if (DROGON_CXX_STANDARD EQUAL 17)
    message(STATUS "use c++17")
    include(CheckCXXSourceCompiles)
    set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
    set(_drogon_saved_cxx_standard "${CMAKE_CXX_STANDARD}")
    set(CMAKE_CXX_STANDARD 17)
    # Formerly cmake/tests/check_has_std_filesystem_path.cc
    check_cxx_source_compiles([=[
#include <filesystem>

int main()
{
    std::filesystem::path aPath("../");
    return 0;
}
]=] check_filesystem_path)
    set(CMAKE_CXX_STANDARD "${_drogon_saved_cxx_standard}")
    unset(_drogon_saved_cxx_standard)
    set(CMAKE_TRY_COMPILE_TARGET_TYPE)
    if (NOT check_filesystem_path)
      message(FATAL_ERROR "The std::filesystem seems to be a partial implementation,"
        " please use a newer compiler")
    endif()
else ()
    message(STATUS "use c++20")
endif ()


option(HAS_STD_FILESYSTEM_PATH "use std::filesystem" ON)
if(TARGET std::filesystem)
  get_property(CAN_LINK_FS TARGET std::filesystem PROPERTY INTERFACE_LINK_LIBRARIES SET)
  if ( CAN_LINK_FS )
    target_link_libraries(${PROJECT_NAME} PUBLIC std::filesystem)
  endif()
endif()
if(BUILD_YAML_CONFIG)
    find_package(yaml-cpp QUIET)
    if(yaml-cpp_FOUND)
        if (NOT YAML_CPP_LIBRARIES)
            find_library(YAML_CPP_LINK_LIBRARY "yaml-cpp")
            if(NOT YAML_CPP_LINK_LIBRARY)
                message(STATUS "yaml-cpp not used")
            else()
                message(STATUS "yaml-cpp found ")
                target_link_libraries(${PROJECT_NAME} PUBLIC ${YAML_CPP_LINK_LIBRARY})
                target_compile_definitions(${PROJECT_NAME} PUBLIC HAS_YAML_CPP)
            endif()
        else()
            message(STATUS "yaml-cpp found ")
            target_link_libraries(${PROJECT_NAME} PUBLIC ${YAML_CPP_LIBRARIES})
            target_compile_definitions(${PROJECT_NAME} PUBLIC HAS_YAML_CPP)
        endif()
    else()
        message(STATUS "yaml-cpp not used")
    endif()
else()
    message(STATUS "yaml-cpp not used")
endif(BUILD_YAML_CONFIG)

if (NOT ${CMAKE_SYSTEM_NAME} STREQUAL "FreeBSD"
    AND NOT ${CMAKE_SYSTEM_NAME} STREQUAL "OpenBSD"
    AND NOT WIN32)
    if (DROGON_USE_BOOST_UUID)
        find_package(Boost REQUIRED)
        target_link_libraries(${PROJECT_NAME} PRIVATE Boost::boost)
        add_definitions(-DUSE_BOOST_UUID=1)
    else ()
        add_definitions(-DUSE_BOOST_UUID=0)
        # ---- FindUUID (formerly cmake_modules/FindUUID.cmake) ----
        if(UUID_LIBRARIES AND UUID_INCLUDE_DIRS)
          set(UUID_FOUND TRUE)
        else()
          find_path(
            UUID_INCLUDE_DIR
            NAMES uuid.h
            PATH_SUFFIXES uuid
            HINTS ${UUID_DIR}/include
                  $ENV{UUID_DIR}/include
                  $ENV{UUID_DIR}
                  ${DELTA3D_EXT_DIR}/inc
                  $ENV{DELTA_ROOT}/ext/inc
                  $ENV{DELTA_ROOT}
            PATHS
              ~/Library/Frameworks
              /Library/Frameworks
              /usr/local/include
              /usr/include
              /usr/include/gdal
              /sw/include
              /opt/local/include
              /opt/csw/include
              /opt/include
              [HKEY_LOCAL_MACHINE\\SYSTEM\\CurrentControlSet\\Control\\Session\ Manager\\Environment;OSG_ROOT]/include
              /usr/freeware/include)

          find_library(UUID_LIBRARY
                       NAMES uuid ossp-uuid
                       HINTS ${UUID_DIR}/lib
                             $ENV{UUID_DIR}/lib
                             $ENV{UUID_DIR}
                             ${DELTA3D_EXT_DIR}/lib
                             $ENV{DELTA_ROOT}/ext/lib
                             $ENV{DELTA_ROOT}
                             $ENV{OSG_ROOT}/lib
                       PATHS ~/Library/Frameworks
                             /Library/Frameworks
                             /usr/local/lib
                             /usr/lib
                             /sw/lib
                             /opt/local/lib
                             /opt/csw/lib
                             /opt/lib
                             /usr/freeware/lib64)

          find_library(UUID_LIBRARY_DEBUG
                       NAMES uuidd
                       HINTS ${UUID_DIR}/lib
                             $ENV{UUID_DIR}/lib
                             $ENV{UUID_DIR}
                             ${DELTA3D_EXT_DIR}/lib
                             $ENV{DELTA_ROOT}/ext/lib
                             $ENV{DELTA_ROOT}
                             $ENV{OSG_ROOT}/lib
                       PATHS ~/Library/Frameworks
                             /Library/Frameworks
                             /usr/local/lib
                             /usr/lib
                             /sw/lib
                             /opt/local/lib
                             /opt/csw/lib
                             /opt/lib
                             /usr/freeware/lib64)

          # BSD-derived systems and Apple ship libc UUID support; the old `BSD`
          # variable was never defined, so the relaxation silently never applied.
          if(NOT UUID_LIBRARY AND
             (CMAKE_SYSTEM_NAME MATCHES "FreeBSD|OpenBSD|NetBSD|DragonFly" OR APPLE))
            set(UUID_LIBRARY "")
          endif()

          set(UUID_INCLUDE_DIRS ${UUID_INCLUDE_DIR})
          set(UUID_LIBRARIES ${UUID_LIBRARY})

          if(UUID_INCLUDE_DIRS)
            if((CMAKE_SYSTEM_NAME MATCHES "FreeBSD|OpenBSD|NetBSD|DragonFly" OR APPLE)
               OR UUID_LIBRARIES)
              set(UUID_FOUND TRUE)
            endif()
          endif()

          if(UUID_FOUND)
            if(NOT UUID_FIND_QUIETLY)
              message(STATUS "Found UUID: ${UUID_LIBRARIES}")
            endif()
          endif()
          mark_as_advanced(UUID_INCLUDE_DIRS UUID_LIBRARIES)
        endif()
        if(UUID_FOUND)
          add_library(UUID_lib INTERFACE IMPORTED)
          set_target_properties(UUID_lib
                                PROPERTIES INTERFACE_INCLUDE_DIRECTORIES
                                           "${UUID_INCLUDE_DIRS}"
                                           INTERFACE_LINK_LIBRARIES
                                           "${UUID_LIBRARIES}")
        else()
          set(UUID_LIBRARIES)
          set(UUID_INCLUDE_DIRS)
          message(FATAL_ERROR "Could not find UUID")
        endif()
        target_link_libraries(${PROJECT_NAME} PRIVATE UUID_lib)

        include(CheckCXXSourceCompiles)
        set(_drogon_saved_required_libraries "${CMAKE_REQUIRED_LIBRARIES}")
        set(CMAKE_REQUIRED_LIBRARIES UUID_lib)
        # Formerly cmake/tests/normal_uuid_lib_test.cc
        check_cxx_source_compiles([=[
#include <uuid.h>
int main()
{
    uuid_t uu;
    uuid_generate(uu);
    return 0;
}
]=] normal_uuid)
        # Formerly cmake/tests/ossp_uuid_lib_test.cc
        check_cxx_source_compiles([=[
#include <uuid.h>
int main()
{
    uuid_t *uuid;
    uuid_create(&uuid);
    uuid_make(uuid, UUID_MAKE_V1);
    return 0;
}
]=] ossp_uuid)
        set(CMAKE_REQUIRED_LIBRARIES "${_drogon_saved_required_libraries}")
        unset(_drogon_saved_required_libraries)
        if (normal_uuid)
            add_definitions(-DUSE_OSSP_UUID=0)
        elseif (ossp_uuid)
            add_definitions(-DUSE_OSSP_UUID=1)
        else ()
            message(FATAL_ERROR "uuid lib error: neither the normal nor the OSSP uuid API could be linked; see CMakeError.log")
        endif ()
    endif ()
endif (NOT ${CMAKE_SYSTEM_NAME} STREQUAL "FreeBSD"
    AND NOT ${CMAKE_SYSTEM_NAME} STREQUAL "OpenBSD"
    AND NOT WIN32)

if (BUILD_BROTLI)
    # ---- FindBrotli (formerly cmake_modules/FindBrotli.cmake) ----
    if(APPLE)
        execute_process(
            COMMAND brew --prefix brotli
            OUTPUT_VARIABLE HOMEBREW_BROTLI_PREFIX
            OUTPUT_STRIP_TRAILING_WHITESPACE
            ERROR_QUIET
        )
        if(HOMEBREW_BROTLI_PREFIX)
            list(APPEND CMAKE_PREFIX_PATH ${HOMEBREW_BROTLI_PREFIX})
        endif()
    endif()

    find_path(BROTLI_INCLUDE_DIR "brotli/decode.h")

    find_library(BROTLICOMMON_LIBRARY NAMES brotlicommon brotlicommon-static)
    find_library(BROTLIDEC_LIBRARY NAMES brotlidec brotlidec-static)
    find_library(BROTLIENC_LIBRARY NAMES brotlienc brotlienc-static)

    find_package_handle_standard_args(Brotli
                                      REQUIRED_VARS
                                      BROTLIDEC_LIBRARY
                                      BROTLIENC_LIBRARY
                                      BROTLICOMMON_LIBRARY
                                      BROTLI_INCLUDE_DIR
                                      FAIL_MESSAGE
                                      "Could NOT find BROTLI")

    set(BROTLI_INCLUDE_DIRS ${BROTLI_INCLUDE_DIR})
    set(BROTLI_LIBRARIES ${BROTLIDEC_LIBRARY}
                         ${BROTLIENC_LIBRARY} ${BROTLICOMMON_LIBRARY})

    if(Brotli_FOUND)
      add_library(Brotli_lib INTERFACE IMPORTED)
      set_target_properties(Brotli_lib
                            PROPERTIES INTERFACE_INCLUDE_DIRECTORIES
                                       "${BROTLI_INCLUDE_DIRS}"
                                       INTERFACE_LINK_LIBRARIES
                                       "${BROTLI_LIBRARIES}")
    endif()
    if (Brotli_FOUND)
        message(STATUS "Brotli found")
        add_definitions(-DUSE_BROTLI)
        target_link_libraries(${PROJECT_NAME} PRIVATE Brotli_lib)
    endif (Brotli_FOUND)
endif (BUILD_BROTLI)

if (BUILD_ZSTD)
    # ---- FindZSTD (formerly cmake_modules/FindZSTD.cmake) ----
    if(APPLE)
        execute_process(
            COMMAND brew --prefix zstd
            OUTPUT_VARIABLE HOMEBREW_ZSTD_PREFIX
            OUTPUT_STRIP_TRAILING_WHITESPACE
            ERROR_QUIET
        )
        if(HOMEBREW_ZSTD_PREFIX)
            list(APPEND CMAKE_PREFIX_PATH ${HOMEBREW_ZSTD_PREFIX})
        endif()
    endif()

    find_path(ZSTD_INCLUDE_DIR "zstd.h")

    find_library(ZSTD_LIBRARY NAMES zstd zstd_static libzstd libzstd_static)

    find_package_handle_standard_args(ZSTD
                                      REQUIRED_VARS
                                      ZSTD_LIBRARY
                                      ZSTD_INCLUDE_DIR
                                      FAIL_MESSAGE
                                      "Could NOT find ZSTD")

    set(ZSTD_INCLUDE_DIRS ${ZSTD_INCLUDE_DIR})
    set(ZSTD_LIBRARIES ${ZSTD_LIBRARY})

    if(ZSTD_FOUND AND NOT TARGET ZSTD_lib)
      add_library(ZSTD_lib INTERFACE IMPORTED)
      set_target_properties(ZSTD_lib
                            PROPERTIES INTERFACE_INCLUDE_DIRECTORIES
                                       "${ZSTD_INCLUDE_DIRS}"
                                       INTERFACE_LINK_LIBRARIES
                                       "${ZSTD_LIBRARIES}")
    endif()

    mark_as_advanced(ZSTD_INCLUDE_DIR ZSTD_LIBRARY)
    if (ZSTD_FOUND)
        message(STATUS "Zstd found")
        add_definitions(-DUSE_ZSTD)
        target_link_libraries(${PROJECT_NAME} PRIVATE ZSTD_lib)
    endif (ZSTD_FOUND)
endif (BUILD_ZSTD)

set(DROGON_SOURCES
    lib/src/AOPAdvice.cc
    lib/src/AccessLogger.cc
    lib/src/HealthCheck.cc
    lib/src/Tracing.cc
    lib/src/Cors.cc
    lib/src/SecurityHeaders.cc
    lib/src/HeaderPropagator.cc
    lib/src/ExceptionHandler.cc
    lib/src/OtlpExporter.cc
    lib/src/Alerting.cc
    lib/src/ErrorInjection.cc
    lib/src/CongestionControl.cc
    lib/src/CacheFile.cc
    lib/src/ConfigAdapterManager.cc
    lib/src/ConfigLoader.cc
    lib/src/Cookie.cc
    lib/src/DrClassMap.cc
    lib/src/DrTemplateBase.cc
    lib/src/MiddlewaresFunction.cc
    lib/src/FixedWindowRateLimiter.cc
    lib/src/GlobalFilters.cc
    lib/src/Histogram.cc
    lib/src/Hodor.cc
    lib/src/HttpAppFrameworkImpl.cc
    lib/src/HttpBinder.cc
    lib/src/HttpClientImpl.cc
    lib/src/HttpConnectionLimit.cc
    lib/src/HttpControllerBinder.cc
    lib/src/HttpControllersRouter.cc
    lib/src/HttpFileImpl.cc
    lib/src/HttpFileUploadRequest.cc
    lib/src/HttpRequestImpl.cc
    lib/src/HttpRequestParser.cc
    lib/src/RequestStream.cc
    lib/src/HttpResponseImpl.cc
    lib/src/HttpResponseParser.cc
    lib/src/HttpServer.cc
    lib/src/HttpUtils.cc
    lib/src/HttpViewData.cc
    lib/src/IntranetIpFilter.cc
    lib/src/JsonConfigAdapter.cc
    lib/src/ListenerManager.cc
    lib/src/LocalHostFilter.cc
    lib/src/MultiPart.cc
    lib/src/MultipartStreamParser.cc
    lib/src/NotFound.cc
    lib/src/PluginsManager.cc
    lib/src/PromExporter.cc
    lib/src/RangeParser.cc
    lib/src/RateLimiter.cc
    lib/src/RealIpResolver.cc
    lib/src/SecureSSLRedirector.cc
    lib/src/Redirector.cc
    lib/src/SessionManager.cc
    lib/src/SlashRemover.cc
    lib/src/SlidingWindowRateLimiter.cc
    lib/src/StaticFileRouter.cc
    lib/src/TaskTimeoutFlag.cc
    lib/src/TokenBucketRateLimiter.cc
    lib/src/Utilities.cc
    lib/src/WebSocketClientImpl.cc
    lib/src/WebSocketConnectionImpl.cc
    lib/src/YamlConfigAdapter.cc
    lib/src/drogon_test.cc
    lib/src/PasswordHash.cc
    lib/src/DynamicConfig.cc
    lib/src/JsonValue.cc
    lib/src/Arena.cc
    lib/src/DistLock.cc
    lib/src/JsonicBridge.cc)
set(private_headers
    lib/src/AOPAdvice.h
    lib/src/CacheFile.h
    lib/src/ConfigLoader.h
    lib/src/ControllerBinderBase.h
    lib/src/MiddlewaresFunction.h
    lib/src/HttpAppFrameworkImpl.h
    lib/src/HttpClientImpl.h
    lib/src/HttpConnectionLimit.h
    lib/src/HttpControllerBinder.h
    lib/src/HttpControllersRouter.h
    lib/src/HttpFileImpl.h
    lib/src/HttpFileUploadRequest.h
    lib/src/HttpMessageBody.h
    lib/src/HttpRequestImpl.h
    lib/src/HttpRequestParser.h
    lib/src/HttpResponseImpl.h
    lib/src/HttpResponseParser.h
    lib/src/HttpServer.h
    lib/src/HttpUtils.h
    lib/src/impl_forwards.h
    lib/src/ListenerManager.h
    lib/src/PluginsManager.h
    lib/src/SessionManager.h
    lib/src/SpinLock.h
    lib/src/StaticFileRouter.h
    lib/src/TaskTimeoutFlag.h
    lib/src/WebSocketClientImpl.h
    lib/src/WebSocketConnectionImpl.h
    lib/src/FixedWindowRateLimiter.h
    lib/src/SlidingWindowRateLimiter.h
    lib/src/TokenBucketRateLimiter.h
    lib/src/ConfigAdapterManager.h
    lib/src/JsonConfigAdapter.h
    lib/src/YamlConfigAdapter.h
    lib/src/ConfigAdapter.h
    lib/src/MultipartStreamParser.h)
set(DROGON_SOURCES
    ${DROGON_SOURCES}
    lib/src/SharedLibManager.cc)
set(private_headers
    ${private_headers}
    lib/src/SharedLibManager.h)
if(DROGON_BUILD_HTTP_NOSQL)
    set(DROGON_SOURCES ${DROGON_SOURCES}
        lib/orm_lib/nosql_lib/clickhouse/src/ClickHouseClientImpl.cc
        lib/orm_lib/nosql_lib/elasticsearch/src/ElasticsearchClientImpl.cc
        lib/orm_lib/nosql_lib/meilisearch/src/MeilisearchClientImpl.cc
        lib/orm_lib/nosql_lib/qdrant/src/QdrantClientImpl.cc
        lib/orm_lib/nosql_lib/milvus/src/MilvusClientImpl.cc)
    set(private_headers ${private_headers}
        lib/orm_lib/nosql_lib/clickhouse/src/ClickHouseClientImpl.h
        lib/orm_lib/nosql_lib/elasticsearch/src/ElasticsearchClientImpl.h
        lib/orm_lib/nosql_lib/meilisearch/src/MeilisearchClientImpl.h
        lib/orm_lib/nosql_lib/qdrant/src/QdrantClientImpl.h
        lib/orm_lib/nosql_lib/milvus/src/MilvusClientImpl.h)
endif()
if(DROGON_BUILD_MCP)
    set(DROGON_SOURCES ${DROGON_SOURCES}
        lib/src/mcp/McpClient.cc
        lib/src/mcp/McpServer.cc)
    if(EXISTS ${PROJECT_SOURCE_DIR}/lib/src/mcp/McpProcessTransport.cc)
        set(DROGON_SOURCES ${DROGON_SOURCES} lib/src/mcp/McpProcessTransport.cc)
    endif()
endif()
if(DROGON_BUILD_AI)
    set(DROGON_SOURCES ${DROGON_SOURCES} lib/src/ai/LlmGateway.cc)
endif()
if(EXISTS ${PROJECT_SOURCE_DIR}/lib/src/Sse.cc)
    set(DROGON_SOURCES ${DROGON_SOURCES} lib/src/Sse.cc)
endif()
if(DROGON_BUILD_S3 AND EXISTS ${PROJECT_SOURCE_DIR}/lib/src/s3/S3Client.cc)
    set(DROGON_SOURCES ${DROGON_SOURCES} lib/src/s3/S3Client.cc)
endif()
file(GLOB _drogon_security_sources CONFIGURE_DEPENDS
     ${PROJECT_SOURCE_DIR}/lib/src/security/*.cc)
if(_drogon_security_sources)
    set(DROGON_SOURCES ${DROGON_SOURCES} ${_drogon_security_sources})
endif()
if(EXISTS ${PROJECT_SOURCE_DIR}/lib/src/IdempotencyFilter.cc)
    set(DROGON_SOURCES ${DROGON_SOURCES} lib/src/IdempotencyFilter.cc)
endif()
if(EXISTS ${PROJECT_SOURCE_DIR}/lib/src/AsyncFile.cc)
    set(DROGON_SOURCES ${DROGON_SOURCES} lib/src/AsyncFile.cc)
endif()
if(EXISTS ${PROJECT_SOURCE_DIR}/lib/src/PeriodicTask.cc)
    set(DROGON_SOURCES ${DROGON_SOURCES} lib/src/PeriodicTask.cc)
endif()
if(EXISTS ${PROJECT_SOURCE_DIR}/lib/src/smtp/SmtpClient.cc)
    set(DROGON_SOURCES ${DROGON_SOURCES} lib/src/smtp/SmtpClient.cc)
endif()
if(EXISTS ${PROJECT_SOURCE_DIR}/lib/src/jobs/JobQueue.cc)
    set(DROGON_SOURCES ${DROGON_SOURCES} lib/src/jobs/JobQueue.cc)
endif()
if(DROGON_BUILD_GRAPHQL AND EXISTS ${PROJECT_SOURCE_DIR}/lib/src/graphql/GraphQL.cc)
    set(DROGON_SOURCES ${DROGON_SOURCES} lib/src/graphql/GraphQL.cc)
endif()
if(DROGON_BUILD_MEDIA AND EXISTS ${PROJECT_SOURCE_DIR}/lib/src/media/LiveStreamEngine.cc)
    set(DROGON_SOURCES ${DROGON_SOURCES} lib/src/media/LiveStreamEngine.cc)
endif()
if(DROGON_BUILD_MEDIA AND EXISTS ${PROJECT_SOURCE_DIR}/lib/src/media/HlsSegmenter.cc)
    set(DROGON_SOURCES ${DROGON_SOURCES} lib/src/media/HlsSegmenter.cc)
endif()
if(DROGON_BUILD_MEDIA AND EXISTS ${PROJECT_SOURCE_DIR}/lib/src/media/DashManifest.cc)
    set(DROGON_SOURCES ${DROGON_SOURCES} lib/src/media/DashManifest.cc)
endif()
if(DROGON_BUILD_MEDIA AND EXISTS ${PROJECT_SOURCE_DIR}/lib/src/media/MediaIngest.cc)
    set(DROGON_SOURCES ${DROGON_SOURCES} lib/src/media/MediaIngest.cc)
endif()
if(DROGON_BUILD_MEDIA AND EXISTS ${PROJECT_SOURCE_DIR}/lib/src/media/MediaHttpHandler.cc)
    set(DROGON_SOURCES ${DROGON_SOURCES} lib/src/media/MediaHttpHandler.cc)
endif()
if(DROGON_BUILD_MEDIA AND EXISTS ${PROJECT_SOURCE_DIR}/lib/src/media/RtpIngest.cc)
    set(DROGON_SOURCES ${DROGON_SOURCES} lib/src/media/RtpIngest.cc)
endif()
if(DROGON_BUILD_S3 AND EXISTS ${PROJECT_SOURCE_DIR}/lib/src/s3/GcsClient.cc)
    set(DROGON_SOURCES ${DROGON_SOURCES} lib/src/s3/GcsClient.cc)
endif()
if(DROGON_BUILD_S3 AND EXISTS ${PROJECT_SOURCE_DIR}/lib/src/s3/AzureBlobClient.cc)
    set(DROGON_SOURCES ${DROGON_SOURCES} lib/src/s3/AzureBlobClient.cc)
endif()
if(EXISTS ${PROJECT_SOURCE_DIR}/lib/src/plugins/DevTools.cc)
    set(DROGON_SOURCES ${DROGON_SOURCES} lib/src/plugins/DevTools.cc)
endif()
if(EXISTS ${PROJECT_SOURCE_DIR}/lib/src/plugins/WasmPlugin.cc)
    set(DROGON_SOURCES ${DROGON_SOURCES} lib/src/plugins/WasmPlugin.cc)
endif()
if(EXISTS ${PROJECT_SOURCE_DIR}/lib/src/notify/NotificationBus.cc)
    set(DROGON_SOURCES ${DROGON_SOURCES} lib/src/notify/NotificationBus.cc)
endif()
if(EXISTS ${PROJECT_SOURCE_DIR}/lib/src/notify/WebhookNotifier.cc)
    set(DROGON_SOURCES ${DROGON_SOURCES} lib/src/notify/WebhookNotifier.cc)
endif()
if(EXISTS ${PROJECT_SOURCE_DIR}/lib/src/notify/FcmNotifier.cc)
    set(DROGON_SOURCES ${DROGON_SOURCES} lib/src/notify/FcmNotifier.cc)
endif()
if(EXISTS ${PROJECT_SOURCE_DIR}/lib/src/notify/ApnsNotifier.cc)
    set(DROGON_SOURCES ${DROGON_SOURCES} lib/src/notify/ApnsNotifier.cc)
endif()
if(EXISTS ${PROJECT_SOURCE_DIR}/lib/src/notify/SmsWebhookNotifier.cc)
    set(DROGON_SOURCES ${DROGON_SOURCES} lib/src/notify/SmsWebhookNotifier.cc)
endif()
if(EXISTS ${PROJECT_SOURCE_DIR}/lib/src/discovery/Discovery.cc)
    set(DROGON_SOURCES ${DROGON_SOURCES} lib/src/discovery/Discovery.cc)
endif()
if(EXISTS ${PROJECT_SOURCE_DIR}/lib/src/wasm/WasmRuntime.cc)
    set(DROGON_SOURCES ${DROGON_SOURCES} lib/src/wasm/WasmRuntime.cc)
endif()

if (BUILD_POSTGRESQL)
    # ---- Findpg (formerly cmake_modules/Findpg.cmake) ----
    if(APPLE)
        execute_process(
            COMMAND brew --prefix libpq
            OUTPUT_VARIABLE HOMEBREW_PG_PREFIX
            OUTPUT_STRIP_TRAILING_WHITESPACE
            ERROR_QUIET
        )
        if(HOMEBREW_PG_PREFIX)
            list(APPEND CMAKE_PREFIX_PATH ${HOMEBREW_PG_PREFIX})
        endif()
    endif()

    find_package(PostgreSQL)
    if(PostgreSQL_FOUND)
      set(PG_LIBRARIES ${PostgreSQL_LIBRARIES})
      set(PG_INCLUDE_DIRS ${PostgreSQL_INCLUDE_DIRS})
      message(STATUS "pg inc: " ${PostgreSQL_INCLUDE_DIRS})
      add_library(pg_lib INTERFACE IMPORTED)
      set_target_properties(pg_lib
                            PROPERTIES INTERFACE_INCLUDE_DIRECTORIES
                                       "${PostgreSQL_INCLUDE_DIRS}"
                                       INTERFACE_LINK_LIBRARIES
                                       "${PostgreSQL_LIBRARIES}")
      mark_as_advanced(PG_INCLUDE_DIRS PG_LIBRARIES)
    endif()
    find_package_handle_standard_args(pg
                                      DEFAULT_MSG
                                      PG_LIBRARIES
                                      PG_INCLUDE_DIRS)
    if (pg_FOUND)
        message(STATUS "libpq inc path:" ${PG_INCLUDE_DIRS})
        message(STATUS "libpq lib:" ${PG_LIBRARIES})
        target_link_libraries(${PROJECT_NAME} PRIVATE pg_lib)
        set(DROGON_SOURCES
            ${DROGON_SOURCES}
            lib/orm_lib/src/postgresql_impl/PostgreSQLResultImpl.cc
            lib/orm_lib/src/postgresql_impl/PgListener.cc)
        set(private_headers
            ${private_headers}
            lib/orm_lib/src/postgresql_impl/PostgreSQLResultImpl.h
            lib/orm_lib/src/postgresql_impl/PgListener.h)
        if (LIBPQ_BATCH_MODE)
            include(CheckCXXSourceCompiles)
            set(_drogon_saved_required_libraries "${CMAKE_REQUIRED_LIBRARIES}")
            set(_drogon_saved_required_includes "${CMAKE_REQUIRED_INCLUDES}")
            set(CMAKE_REQUIRED_LIBRARIES ${PostgreSQL_LIBRARIES})
            set(CMAKE_REQUIRED_INCLUDES ${PostgreSQL_INCLUDE_DIR})
            # Formerly cmake/tests/test_libpq_batch_mode.cc
            check_cxx_source_compiles([=[
#include <libpq-fe.h>

int main()
{
    PQenterPipelineMode(NULL);
    PQexitPipelineMode(NULL);
    PQpipelineSync(NULL);
    PQpipelineStatus(NULL);
}
]=] libpq_supports_batch)
            set(CMAKE_REQUIRED_LIBRARIES "${_drogon_saved_required_libraries}")
            set(CMAKE_REQUIRED_INCLUDES "${_drogon_saved_required_includes}")
            unset(_drogon_saved_required_libraries)
            unset(_drogon_saved_required_includes)
        endif (LIBPQ_BATCH_MODE)
        if (libpq_supports_batch)
            message(STATUS "The libpq supports batch mode")
            option(LIBPQ_SUPPORTS_BATCH_MODE "libpq batch mode" ON)
            set(DROGON_SOURCES
                ${DROGON_SOURCES}
                lib/orm_lib/src/postgresql_impl/PgBatchConnection.cc)
        else (libpq_supports_batch)
            option(LIBPQ_SUPPORTS_BATCH_MODE "libpq batch mode" OFF)
            set(DROGON_SOURCES
                ${DROGON_SOURCES}
                lib/orm_lib/src/postgresql_impl/PgConnection.cc)
            set(private_headers
                ${private_headers}
                lib/orm_lib/src/postgresql_impl/PgConnection.h)
        endif (libpq_supports_batch)
    endif (pg_FOUND)
endif (BUILD_POSTGRESQL)

if (BUILD_MYSQL)
    # ---- FindMySQL (formerly cmake_modules/FindMySQL.cmake) ----
    find_path(MARIADB_INCLUDE_DIRS
              NAMES mysql.h
              PATH_SUFFIXES mariadb
              PATHS /usr/include/mysql
                    /usr/local/include/mysql
                    /usr/include/mariadb
                    /usr/local/include/mariadb
                    /opt/mysql/mysql/include
                    /opt/mysql/mysql/include/mysql
                    /opt/mysql/include
                    /opt/local/include/mysql5
                    /usr/local/mysql/include
                    /usr/local/mysql/include/mysql
                    /usr/local/mariadb/include
                    /usr/local/mariadb/include/mariadb
                    /opt/rh/rh-mariadb105/root/usr/include
                    /opt/rh/rh-mariadb105/root/usr/include/mysql
                    $ENV{ProgramFiles}/MySQL/*/include
                    $ENV{SystemDrive}/MySQL/*/include)

    find_path(MYSQL_INCLUDE_DIRS
              NAMES mysql.h
              PATH_SUFFIXES mysql
              PATHS /usr/include/mysql
                    /usr/local/include/mysql
                    /usr/include/mariadb
                    /usr/local/include/mariadb
                    /opt/mysql/mysql/include
                    /opt/mysql/mysql/include/mysql
                    /opt/mysql/include
                    /opt/local/include/mysql5
                    /usr/local/mysql/include
                    /usr/local/mysql/include/mysql
                    /usr/local/mariadb/include
                    /usr/local/mariadb/include/mariadb
                    /opt/rh/rh-mariadb105/root/usr/include
                    /opt/rh/rh-mariadb105/root/usr/include/mysql
                    $ENV{ProgramFiles}/MySQL/*/include
                    $ENV{SystemDrive}/MySQL/*/include)

    if(EXISTS "${MARIADB_INCLUDE_DIRS}/mysql.h")
      set(MYSQL_INCLUDE_DIRS ${MARIADB_INCLUDE_DIRS})
    elseif(EXISTS "${MYSQL_INCLUDE_DIRS}/mysql.h")

    elseif(EXISTS "${MYSQL_INCLUDE_DIRS}/mysql/mysql.h")
      set(MYSQL_INCLUDE_DIRS ${MYSQL_INCLUDE_DIRS}/mysql)
    endif()
    if(WIN32)
      if(CMAKE_BUILD_TYPE STREQUAL Debug)
        set(libsuffixDist debug)
        set(libsuffixBuild Debug)
      else(CMAKE_BUILD_TYPE STREQUAL Debug)
        set(libsuffixDist opt)
        set(libsuffixBuild Release)
        add_definitions(-DDBUG_OFF)
      endif(CMAKE_BUILD_TYPE STREQUAL Debug)

      find_library(MYSQL_LIBRARIES
                   NAMES mariadbclient
                   PATHS $ENV{MYSQL_DIR}/lib/${libsuffixDist}
                         $ENV{MYSQL_DIR}/libmysql
                         $ENV{MYSQL_DIR}/libmysql/${libsuffixBuild}
                         $ENV{MYSQL_DIR}/client/${libsuffixBuild}
                         $ENV{MYSQL_DIR}/libmysql/${libsuffixBuild}
                         $ENV{ProgramFiles}/MySQL/*/lib/${libsuffixDist}
                         $ENV{SystemDrive}/MySQL/*/lib/${libsuffixDist})
    else(WIN32)
      find_library(MYSQL_LIBRARIES
                   NAMES mysqlclient_r mariadbclient mariadb
                   PATHS /usr/lib/mysql
                         /usr/lib/mariadb
                         /usr/local/lib/mysql
                         /usr/local/lib/mariadb
                         /usr/local/mysql/lib
                         /usr/local/mysql/lib/mysql
                         /opt/local/mysql5/lib
                         /opt/local/lib/mysql5/mysql
                         /opt/mysql/mysql/lib/mysql
                         /opt/mysql/lib/mysql
                         /opt/rh/rh-mariadb105/root/usr/lib64)
    endif(WIN32)

    if(MYSQL_INCLUDE_DIRS AND MYSQL_LIBRARIES)
      message(STATUS "MySQL Include dir: ${MYSQL_INCLUDE_DIRS}")
      message(STATUS "MySQL client libraries: ${MYSQL_LIBRARIES}")
    endif(MYSQL_INCLUDE_DIRS AND MYSQL_LIBRARIES)

    find_package_handle_standard_args(MySQL
                                      DEFAULT_MSG
                                      MYSQL_LIBRARIES
                                      MYSQL_INCLUDE_DIRS)
    if(MySQL_FOUND)
      add_library(MySQL_lib UNKNOWN IMPORTED)
      set_target_properties(MySQL_lib PROPERTIES
      INTERFACE_INCLUDE_DIRECTORIES "${MYSQL_INCLUDE_DIRS}"
      IMPORTED_LOCATION "${MYSQL_LIBRARIES}")
      find_package(OpenSSL QUIET)
      if(OpenSSL_FOUND)
        target_link_libraries(MySQL_lib INTERFACE $<LINK_ONLY:OpenSSL::SSL> $<LINK_ONLY:OpenSSL::Crypto>)
        message(STATUS "mysql: OpenSSL found!")
      else()
        message(STATUS "mysql: OpenSSL missing!")
      endif()
    else(MySQL_FOUND)
      set(MYSQL_LIBRARIES)
      set(MYSQL_INCLUDE_DIRS)
    endif(MySQL_FOUND)

    mark_as_advanced(MYSQL_INCLUDE_DIRS MYSQL_LIBRARIES)
    find_package(unofficial-libmariadb QUIET)
    if (MySQL_FOUND)
        target_link_libraries(${PROJECT_NAME} PRIVATE MySQL_lib)
        set(DROGON_FOUND_MYSQL TRUE)
        set(MYSQL_LIB_NAME MySQL_lib)
    elseif (unofficial-libmariadb_FOUND)
        target_link_libraries(${PROJECT_NAME} PRIVATE unofficial::libmariadb)
        set(DROGON_FOUND_MYSQL TRUE)
        set(MYSQL_LIB_NAME unofficial::libmariadb)
    endif ()

    if (DROGON_FOUND_MYSQL)
        message(STATUS "Ok! We find mariadb!")
        if(MYSQL_LIBRARIES)
            string(TOLOWER "${MYSQL_LIBRARIES}" _drogon_mysql_libraries_lower)
            if(_drogon_mysql_libraries_lower MATCHES "mysqlclient" AND NOT _drogon_mysql_libraries_lower MATCHES "mariadb")
                message(WARNING "MySQL client library '${MYSQL_LIBRARIES}' appears to be libmysqlclient (GPLv2), not MariaDB Connector/C (LGPL-2.1). GPLv2 obligations may apply to distributed binaries; prefer libmariadbclient for proprietary/commercial distribution")
            endif()
            unset(_drogon_mysql_libraries_lower)
        endif()
        include(CheckLibraryExists)
        check_library_exists(${MYSQL_LIB_NAME} mysql_optionsv "" HAS_MYSQL_OPTIONSV)
        if (HAS_MYSQL_OPTIONSV)
            message(STATUS "Mariadb support mysql_optionsv")
            add_definitions(-DHAS_MYSQL_OPTIONSV)
        endif(HAS_MYSQL_OPTIONSV)

        set(DROGON_SOURCES
            ${DROGON_SOURCES}
            lib/orm_lib/src/mysql_impl/MysqlConnection.cc
            lib/orm_lib/src/mysql_impl/MysqlResultImpl.cc)
        set(private_headers
            ${private_headers}
            lib/orm_lib/src/mysql_impl/MysqlConnection.h
            lib/orm_lib/src/mysql_impl/MysqlResultImpl.h)
    else (DROGON_FOUND_MYSQL)
        message(STATUS "MySql was not found.")
    endif (DROGON_FOUND_MYSQL)
endif (BUILD_MYSQL)

if (BUILD_SQLITE)
    # ---- FindSQLite3 (formerly cmake_modules/FindSQLite3.cmake) ----
    if(APPLE)
        execute_process(
            COMMAND brew --prefix sqlite3
            OUTPUT_VARIABLE HOMEBREW_SQLITE3_PREFIX
            OUTPUT_STRIP_TRAILING_WHITESPACE
            ERROR_QUIET
        )
        if(HOMEBREW_SQLITE3_PREFIX)
            list(APPEND CMAKE_PREFIX_PATH ${HOMEBREW_SQLITE3_PREFIX})
        endif()
    endif()
    find_path(SQLITE3_INCLUDE_DIRS NAMES sqlite3.h)
    find_library(SQLITE3_LIBRARIES NAMES sqlite3)
    find_package_handle_standard_args(SQLite3
                                      DEFAULT_MSG
                                      SQLITE3_LIBRARIES
                                      SQLITE3_INCLUDE_DIRS)
    if(SQLite3_FOUND AND NOT TARGET SQLite3_lib)
      add_library(SQLite3_lib INTERFACE IMPORTED)
      set_target_properties(SQLite3_lib
                            PROPERTIES INTERFACE_INCLUDE_DIRECTORIES
                                       "${SQLITE3_INCLUDE_DIRS}"
                                       INTERFACE_LINK_LIBRARIES
                                       "${SQLITE3_LIBRARIES}")
    elseif(NOT SQLite3_FOUND)
      set(SQLITE3_LIBRARIES)
      set(SQLITE3_INCLUDE_DIRS)
    endif()

    mark_as_advanced(SQLITE3_INCLUDE_DIRS SQLITE3_LIBRARIES)
    find_package(unofficial-sqlite3 QUIET)
    if (SQLite3_FOUND)
        target_link_libraries(${PROJECT_NAME} PRIVATE SQLite3_lib)
        set(DROGON_FOUND_SQLite3 TRUE)
    elseif (unofficial-sqlite3_FOUND)
        target_link_libraries(${PROJECT_NAME} PRIVATE unofficial::sqlite3::sqlite3)
        set(DROGON_FOUND_SQLite3 TRUE)
    endif ()

    if (DROGON_FOUND_SQLite3)
        message(STATUS "Ok! We find sqlite3!")
        set(DROGON_SOURCES
            ${DROGON_SOURCES}
            lib/orm_lib/src/sqlite3_impl/Sqlite3Connection.cc
            lib/orm_lib/src/sqlite3_impl/Sqlite3ResultImpl.cc)
        set(private_headers
            ${private_headers}
            lib/orm_lib/src/sqlite3_impl/Sqlite3Connection.h
            lib/orm_lib/src/sqlite3_impl/Sqlite3ResultImpl.h)
    else (DROGON_FOUND_SQLite3)
        message(STATUS "sqlite3 was not found.")
    endif (DROGON_FOUND_SQLite3)
endif (BUILD_SQLITE)

if (BUILD_ORACLE OR BUILD_MSSQL)
    find_path(ODBC_INCLUDE_DIR NAMES sql.h)
    find_library(ODBC_LIBRARY NAMES odbc odbc32)
    if (ODBC_INCLUDE_DIR AND ODBC_LIBRARY)
        message(STATUS "Ok! We find ODBC!")
        add_definitions(-DDROGON_USE_ODBC)
        include_directories(${ODBC_INCLUDE_DIR})
        target_link_libraries(${PROJECT_NAME} PRIVATE ${ODBC_LIBRARY})
        set(DROGON_SOURCES
            ${DROGON_SOURCES}
            lib/orm_lib/src/odbc_impl/OdbcConnection.cc
            lib/orm_lib/src/odbc_impl/OdbcResultImpl.cc)
        set(private_headers
            ${private_headers}
            lib/orm_lib/src/odbc_impl/OdbcConnection.h
            lib/orm_lib/src/odbc_impl/OdbcResultImpl.h)
    else ()
        message(STATUS "ODBC was not found, Oracle/MSSQL support disabled.")
    endif ()
endif ()

if (BUILD_REDIS)
    # ---- FindHiredis (formerly cmake_modules/FindHiredis.cmake) ----
    if(APPLE)
        execute_process(
            COMMAND brew --prefix hiredis
            OUTPUT_VARIABLE HOMEBREW_HIREDIS_PREFIX
            OUTPUT_STRIP_TRAILING_WHITESPACE
            ERROR_QUIET
        )
        if(HOMEBREW_HIREDIS_PREFIX)
            list(APPEND CMAKE_PREFIX_PATH ${HOMEBREW_HIREDIS_PREFIX})
        endif()
    endif()

    if (HIREDIS_INCLUDE_DIRS AND HIREDIS_LIBRARIES)
        set(HIREDIS_FIND_QUIETLY TRUE)
        set(Hiredis_FOUND TRUE)
    else ()
        find_path(
                HIREDIS_INCLUDE_DIR
                NAMES hiredis/hiredis.h
                HINTS ${HIREDIS_ROOT_DIR}
                PATH_SUFFIXES include)

        find_library(
                HIREDIS_LIBRARY
                NAMES hiredis
                HINTS ${HIREDIS_ROOT_DIR}
                PATH_SUFFIXES ${CMAKE_INSTALL_LIBDIR})

        set(HIREDIS_INCLUDE_DIRS ${HIREDIS_INCLUDE_DIR})
        set(HIREDIS_LIBRARIES ${HIREDIS_LIBRARY})

        find_package_handle_standard_args(
                Hiredis DEFAULT_MSG HIREDIS_LIBRARY HIREDIS_INCLUDE_DIR)

        mark_as_advanced(HIREDIS_LIBRARY HIREDIS_INCLUDE_DIR)
    endif ()

    if(Hiredis_FOUND)
        add_library(Hiredis_lib INTERFACE IMPORTED)
        set_target_properties(Hiredis_lib
                PROPERTIES INTERFACE_INCLUDE_DIRECTORIES
                "${HIREDIS_INCLUDE_DIRS}"
                INTERFACE_LINK_LIBRARIES
                "${HIREDIS_LIBRARIES}")
    endif()

    if(Hiredis_FOUND AND WIN32 AND MINGW)
        target_link_libraries(Hiredis_lib INTERFACE ws2_32 secur32 crypt32 bcrypt zstd curl shlwapi)
    endif()
    if (Hiredis_FOUND)
        add_definitions(-DUSE_REDIS)
        target_link_libraries(${PROJECT_NAME} PRIVATE Hiredis_lib)
        set(DROGON_SOURCES
            ${DROGON_SOURCES}
            lib/orm_lib/nosql_lib/redis/src/RedisClientImpl.cc
            lib/orm_lib/nosql_lib/redis/src/RedisClientLockFree.cc
            lib/orm_lib/nosql_lib/redis/src/RedisClientManager.cc
            lib/orm_lib/nosql_lib/redis/src/RedisConnection.cc
            lib/orm_lib/nosql_lib/redis/src/RedisResult.cc
            lib/orm_lib/nosql_lib/redis/src/RedisTransactionImpl.cc
            lib/orm_lib/nosql_lib/redis/src/SubscribeContext.cc
            lib/orm_lib/nosql_lib/redis/src/RedisSubscriberImpl.cc)
        set(private_headers
            ${private_headers}
            lib/orm_lib/nosql_lib/redis/src/RedisClientImpl.h
            lib/orm_lib/nosql_lib/redis/src/RedisClientLockFree.h
            lib/orm_lib/nosql_lib/redis/src/RedisConnection.h
            lib/orm_lib/nosql_lib/redis/src/RedisTransactionImpl.h
            lib/orm_lib/nosql_lib/redis/src/SubscribeContext.h
            lib/orm_lib/nosql_lib/redis/src/RedisSubscriberImpl.h)

    endif (Hiredis_FOUND)
endif (BUILD_REDIS)

CMAKE_DEPENDENT_OPTION(BUILD_MONGO "Build with MongoDB support" ON "BUILD_ORM" OFF)
if (BUILD_MONGO)
    find_package(PkgConfig QUIET)
    if (PkgConfig_FOUND)
        pkg_check_modules(MONGOC IMPORTED_TARGET libmongoc-1.0)
    endif ()
    if (MONGOC_FOUND)
        add_definitions(-DUSE_MONGO)
        target_link_libraries(${PROJECT_NAME} PRIVATE PkgConfig::MONGOC)
        set(DROGON_SOURCES
            ${DROGON_SOURCES}
            lib/orm_lib/nosql_lib/mongodb/src/MongoClientImpl.cc)
        set(private_headers
            ${private_headers}
            lib/orm_lib/nosql_lib/mongodb/src/MongoClientImpl.h)
    else ()
        set(DROGON_SOURCES
            ${DROGON_SOURCES}
            lib/orm_lib/nosql_lib/mongodb/src/MongoClientSkipped.cc)
    endif ()
endif (BUILD_MONGO)

CMAKE_DEPENDENT_OPTION(BUILD_KAFKA "Build with Kafka support" ON "BUILD_ORM" OFF)
if (BUILD_KAFKA)
    find_package(PkgConfig QUIET)
    if (PkgConfig_FOUND)
        pkg_check_modules(RDKAFKA IMPORTED_TARGET rdkafka)
    endif ()
    if (RDKAFKA_FOUND)
        add_definitions(-DUSE_KAFKA)
        target_link_libraries(${PROJECT_NAME} PRIVATE PkgConfig::RDKAFKA)
        set(DROGON_SOURCES
            ${DROGON_SOURCES}
            lib/orm_lib/nosql_lib/kafka/src/KafkaProducerImpl.cc
            lib/orm_lib/nosql_lib/kafka/src/KafkaConsumerImpl.cc)
        set(private_headers
            ${private_headers}
            lib/orm_lib/nosql_lib/kafka/src/KafkaProducerImpl.h
            lib/orm_lib/nosql_lib/kafka/src/KafkaConsumerImpl.h
            lib/orm_lib/nosql_lib/kafka/src/KafkaImplCommon.h)
    else ()
        set(DROGON_SOURCES
            ${DROGON_SOURCES}
            lib/orm_lib/nosql_lib/kafka/src/KafkaSkipped.cc)
    endif ()
endif (BUILD_KAFKA)

CMAKE_DEPENDENT_OPTION(BUILD_RABBITMQ "Build with RabbitMQ support" ON "BUILD_ORM" OFF)
if (BUILD_RABBITMQ)
    find_package(PkgConfig QUIET)
    if (PkgConfig_FOUND)
        pkg_check_modules(RABBITMQ IMPORTED_TARGET librabbitmq)
    endif ()
    if (RABBITMQ_FOUND)
        add_definitions(-DUSE_RABBITMQ)
        target_link_libraries(${PROJECT_NAME} PRIVATE PkgConfig::RABBITMQ)
        set(DROGON_SOURCES
            ${DROGON_SOURCES}
            lib/orm_lib/nosql_lib/rabbitmq/src/RabbitProducerImpl.cc
            lib/orm_lib/nosql_lib/rabbitmq/src/RabbitConsumerImpl.cc)
        set(private_headers
            ${private_headers}
            lib/orm_lib/nosql_lib/rabbitmq/src/RabbitProducerImpl.h
            lib/orm_lib/nosql_lib/rabbitmq/src/RabbitConsumerImpl.h
            lib/orm_lib/nosql_lib/rabbitmq/src/RabbitImplCommon.h)
    else ()
        set(DROGON_SOURCES
            ${DROGON_SOURCES}
            lib/orm_lib/nosql_lib/rabbitmq/src/RabbitSkipped.cc)
    endif ()
endif (BUILD_RABBITMQ)

find_package(PkgConfig QUIET)
if (PkgConfig_FOUND)
    pkg_check_modules(NGHTTP2 IMPORTED_TARGET libnghttp2)
endif ()
if (NGHTTP2_FOUND)
    add_definitions(-DUSE_HTTP2)
    target_link_libraries(${PROJECT_NAME} PRIVATE PkgConfig::NGHTTP2)
else ()
    message(STATUS "libnghttp2 not found, HTTP/2 server support disabled "
                   "(install libnghttp2-dev to enable)")
endif ()
set(DROGON_SOURCES ${DROGON_SOURCES} lib/src/http2/Http2Server.cc
                                   lib/src/http2/Http2Client.cc)
set(private_headers ${private_headers} lib/src/http2/Http2Server.h
                                  lib/src/http2/Http2Client.h)
find_package(PkgConfig QUIET)
if (PkgConfig_FOUND)
    pkg_check_modules(GRPCPP IMPORTED_TARGET grpc++)
    pkg_check_modules(PROTOBUF IMPORTED_TARGET protobuf)
endif ()
if (DROGON_BUILD_GRPC AND GRPCPP_FOUND AND PROTOBUF_FOUND)
    add_definitions(-DUSE_GRPC)
    target_include_directories(
        ${PROJECT_NAME}
        PUBLIC $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/lib/grpc_lib/inc>)
    target_link_libraries(${PROJECT_NAME} PUBLIC PkgConfig::GRPCPP
                                                 PkgConfig::PROTOBUF)
    set(DROGON_SOURCES ${DROGON_SOURCES} lib/grpc_lib/src/GrpcClientImpl.cc)
    set(DROGON_SOURCES ${DROGON_SOURCES} lib/grpc_lib/src/GrpcServer.cc)
    set(private_headers ${private_headers} lib/grpc_lib/src/GrpcClientImpl.h)
else ()
    message(STATUS "gRPC support disabled (DROGON_BUILD_GRPC=OFF or libgrpc++/protobuf not found; skipped shim)")
    set(DROGON_SOURCES ${DROGON_SOURCES} lib/grpc_lib/src/GrpcClientSkipped.cc)
    set(DROGON_SOURCES ${DROGON_SOURCES} lib/grpc_lib/src/GrpcServerSkipped.cc)
endif ()
set(GRPC_HEADERS
    lib/grpc_lib/inc/drogon/grpc/GrpcClient.h
    lib/grpc_lib/inc/drogon/grpc/GrpcResult.h
    lib/grpc_lib/inc/drogon/grpc/GrpcException.h
    lib/grpc_lib/inc/drogon/grpc/GrpcServer.h)
install(FILES ${GRPC_HEADERS}
        DESTINATION ${INSTALL_INCLUDE_DIR}/drogon/grpc)

if (NOT Hiredis_FOUND)
    set(DROGON_SOURCES
        ${DROGON_SOURCES}
        lib/src/RedisClientSkipped.cc
        lib/src/RedisResultSkipped.cc
        lib/src/RedisClientManagerSkipped.cc)
    set(private_headers
        ${private_headers}
        lib/src/RedisClientManager.h)
endif (NOT Hiredis_FOUND)

find_package(ZLIB REQUIRED)
target_link_libraries(${PROJECT_NAME} PRIVATE ZLIB::ZLIB)
find_package(OpenSSL REQUIRED)
find_library(ARGON2_LIBRARY NAMES argon2)
if(NOT ARGON2_LIBRARY)
    message(FATAL_ERROR "libargon2 not found (install libargon2-dev)")
endif()
target_link_libraries(${PROJECT_NAME} PRIVATE OpenSSL::Crypto ${ARGON2_LIBRARY})
add_library(drogon_jsonic STATIC ${PROJECT_SOURCE_DIR}/lib/jsonic/jsonic/jsonic.cpp)
target_include_directories(drogon_jsonic
                           PUBLIC $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/lib/jsonic/jsonic>)
set_target_properties(drogon_jsonic PROPERTIES
                      CXX_STANDARD 17
                      CXX_STANDARD_REQUIRED ON
                      POSITION_INDEPENDENT_CODE ON)
drogon_apply_strict_warnings(drogon_jsonic)
if(NOT MSVC)
    set(_drogon_jsonic_sanitize "")
    if(DROGON_SANITIZE_ASAN)
        list(APPEND _drogon_jsonic_sanitize "address")
    endif()
    if(DROGON_SANITIZE_UBSAN)
        list(APPEND _drogon_jsonic_sanitize "undefined")
    endif()
    if(DROGON_SANITIZE_TSAN)
        set(_drogon_jsonic_sanitize "thread")
    endif()
    foreach(_san IN LISTS _drogon_jsonic_sanitize)
        target_compile_options(drogon_jsonic PUBLIC -fsanitize=${_san})
        target_link_options(drogon_jsonic PUBLIC -fsanitize=${_san})
    endforeach()
    unset(_drogon_jsonic_sanitize)
    unset(_san)
endif()
if(DROGON_HARDENED_BUILD
   AND CMAKE_SYSTEM_NAME STREQUAL "Linux"
   AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(drogon_jsonic PRIVATE -fstack-protector-strong -D_FORTIFY_SOURCE=3 -fPIE -Wformat -Wformat-security)
    target_link_options(drogon_jsonic PRIVATE -pie -Wl,-z,relro,-z,now)
endif()
if(DROGON_PERF_NATIVE AND NOT MSVC)
    target_compile_options(drogon_jsonic PRIVATE -march=native -O3)
endif()
if(DROGON_PGO_GENERATE AND NOT MSVC)
    target_compile_options(drogon_jsonic PRIVATE -fprofile-generate=${DROGON_PGO_GENERATE})
    target_link_options(drogon_jsonic PRIVATE -fprofile-generate=${DROGON_PGO_GENERATE})
endif()
if(DROGON_PGO_USE AND NOT MSVC)
    target_compile_options(drogon_jsonic PRIVATE -fprofile-use=${DROGON_PGO_USE} -fprofile-correction)
    target_link_options(drogon_jsonic PRIVATE -fprofile-use=${DROGON_PGO_USE})
endif()
if(DROGON_LTO)
    include(CheckIPOSupported)
    check_ipo_supported(RESULT _drogon_jsonic_ipo_supported OUTPUT _drogon_jsonic_ipo_error LANGUAGES CXX)
    if(_drogon_jsonic_ipo_supported)
        if(CMAKE_CXX_COMPILER_ID MATCHES Clang)
            target_compile_options(drogon_jsonic PRIVATE -flto=thin)
            target_link_options(drogon_jsonic PRIVATE -flto=thin)
        else()
            set_property(TARGET drogon_jsonic PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
        endif()
    else()
        message(WARNING "LTO requested (DROGON_LTO) but IPO is not supported for drogon_jsonic: ${_drogon_jsonic_ipo_error}; continuing without LTO for that target")
    endif()
    unset(_drogon_jsonic_ipo_supported)
    unset(_drogon_jsonic_ipo_error)
endif()
target_link_libraries(${PROJECT_NAME} PRIVATE drogon_jsonic)
install(TARGETS drogon_jsonic
        EXPORT DrogonTargets
        ARCHIVE DESTINATION "${INSTALL_LIB_DIR}" COMPONENT lib
        LIBRARY DESTINATION "${INSTALL_LIB_DIR}" COMPONENT lib
        RUNTIME DESTINATION "${INSTALL_BIN_DIR}" COMPONENT bin)

execute_process(COMMAND "git" rev-parse HEAD
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    OUTPUT_VARIABLE GIT_SHA1
    ERROR_QUIET OUTPUT_STRIP_TRAILING_WHITESPACE)
# version.h template (formerly cmake/templates/version.h.in), now inline.
file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/lib/inc/drogon")
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/lib/inc/drogon/version.h.in" [[
#pragma once

#define MAJOR @DROGON_MAJOR_VERSION@
#define MINOR @DROGON_MINOR_VERSION@
#define PATCH @DROGON_PATCH_VERSION@
#define DROGON_VERSION "@DROGON_VERSION_STRING@"
#define DROGON_VERSION_SHA1 "@GIT_SHA1@"
]])
configure_file("${CMAKE_CURRENT_BINARY_DIR}/lib/inc/drogon/version.h.in"
    "${CMAKE_CURRENT_BINARY_DIR}/lib/inc/drogon/version.h" @ONLY)

if (BUILD_CTL)
    if (CMAKE_CROSSCOMPILING)
        find_program(HOST_DROGON_CTL _drogon_ctl)
        if (NOT HOST_DROGON_CTL)
            message(FATAL_ERROR "_drogon_ctl not found on host system")
        endif()
        set(DROGON_CTL "${HOST_DROGON_CTL}")
    else (CMAKE_CROSSCOMPILING)
        set(DROGON_CTL "$<TARGET_FILE:_drogon_ctl>")
    endif (CMAKE_CROSSCOMPILING)
    set(ctl_sources
        drogon/cmd.cc
        drogon/create.cc
        drogon/create_client_sdk.cc
        drogon/create_controller.cc
        drogon/create_filter.cc
        drogon/create_migration.cc
        drogon/create_model.cc
        drogon/create_plugin.cc
        drogon/create_project.cc
        drogon/create_view.cc
        drogon/help.cc
        drogon/install_plugin.cc
        drogon/main.cc
        drogon/migrate.cc
        drogon/package_plugin.cc
        drogon/press.cc
        drogon/version.cc)
    add_executable(_drogon_ctl
                   drogon/main.cc
                   drogon/cmd.cc
                   drogon/create.cc
                   drogon/create_view.cc)
    target_link_libraries(_drogon_ctl ${PROJECT_NAME})
    target_compile_definitions(_drogon_ctl PRIVATE
        DEFAULT_SOURCE_EXTENSION=${DEFAULT_SOURCE_EXTENSION}
        DEFAULT_HEADER_EXTENSION=${DEFAULT_HEADER_EXTENSION}
        )
    file(GLOB SCP_LIST ${PROJECT_SOURCE_DIR}/drogon/templates/*.csp)
    foreach(cspFile ${SCP_LIST})
      message(STATUS "cspFile:" ${cspFile})
      get_filename_component(classname ${cspFile} NAME_WE)
      message(STATUS "view classname:" ${classname})
      add_custom_command(OUTPUT ${classname}.${DEFAULT_HEADER_EXTENSION} ${classname}.${DEFAULT_SOURCE_EXTENSION}
                         COMMAND ${DROGON_CTL}
                                 ARGS
                                 create
                                 view
                                 ${cspFile}
                         DEPENDS ${cspFile}
                         VERBATIM)
      set(TEMPL_SRC ${TEMPL_SRC} ${classname}.${DEFAULT_SOURCE_EXTENSION})
    endforeach()
    add_executable(drogon_ctl ${ctl_sources} ${TEMPL_SRC})
    target_compile_definitions(drogon_ctl PRIVATE
        DEFAULT_SOURCE_EXTENSION=${DEFAULT_SOURCE_EXTENSION}
        DEFAULT_HEADER_EXTENSION=${DEFAULT_HEADER_EXTENSION}
        )
    target_link_libraries(drogon_ctl PRIVATE ${PROJECT_NAME})
    target_include_directories(drogon_ctl PRIVATE ${PROJECT_SOURCE_DIR}/drogon)
    add_dependencies(drogon_ctl _drogon_ctl)
    message(STATUS "bin:" ${INSTALL_BIN_DIR})
    install(TARGETS _drogon_ctl RUNTIME DESTINATION ${INSTALL_BIN_DIR})
    install(TARGETS drogon_ctl RUNTIME DESTINATION ${INSTALL_BIN_DIR})
    set(_drogon_dg_ctl_path "${CMAKE_CURRENT_BINARY_DIR}/dg_ctl")
    if(NOT WIN32 AND NOT CMAKE_VERSION VERSION_LESS 3.14)
        file(CREATE_LINK "${CMAKE_CURRENT_BINARY_DIR}/drogon_ctl"
             "${_drogon_dg_ctl_path}" SYMBOLIC
             RESULT _drogon_dg_ctl_link_result)
    endif()
    if(NOT IS_SYMLINK "${_drogon_dg_ctl_path}")
        file(WRITE "${_drogon_dg_ctl_path}"
             "#!/bin/sh\nexec \"$(dirname \"$0\")/drogon_ctl\" \"$@\"\n")
    endif()
    install(PROGRAMS "${_drogon_dg_ctl_path}" DESTINATION ${INSTALL_BIN_DIR})
    unset(_drogon_dg_ctl_path)
    unset(_drogon_dg_ctl_link_result)
    set(ctl_targets _drogon_ctl drogon_ctl)
    set_property(TARGET ${ctl_targets} PROPERTY CXX_STANDARD ${DROGON_CXX_STANDARD})
    set_property(TARGET ${ctl_targets} PROPERTY CXX_STANDARD_REQUIRED ON)
    set_property(TARGET ${ctl_targets} PROPERTY CXX_EXTENSIONS OFF)
    drogon_apply_strict_warnings(_drogon_ctl)
    drogon_apply_strict_warnings(drogon_ctl)
endif (BUILD_CTL)

if(EXISTS ${PROJECT_SOURCE_DIR}/phase3_tests/phase3_tests.cc AND
   DROGON_BUILD_GRAPHQL AND DROGON_BUILD_MEDIA AND DROGON_BUILD_MCP)
    file(GLOB _phase3_test_sources CONFIGURE_DEPENDS
         ${PROJECT_SOURCE_DIR}/phase3_tests/*.cc)
    foreach(_phase3_test_source IN LISTS _phase3_test_sources)
        if(_phase3_test_source MATCHES "phase_(b42_m|ub)[^/]*_tests\\.cc$")
            list(REMOVE_ITEM _phase3_test_sources ${_phase3_test_source})
        endif()
    endforeach()
    add_executable(phase3_tests ${_phase3_test_sources})
    target_link_libraries(phase3_tests PRIVATE ${PROJECT_NAME})
    set_property(TARGET phase3_tests PROPERTY CXX_STANDARD ${DROGON_CXX_STANDARD})
    set_property(TARGET phase3_tests PROPERTY CXX_STANDARD_REQUIRED ON)
    set_property(TARGET phase3_tests PROPERTY CXX_EXTENSIONS OFF)
    drogon_apply_strict_warnings(phase3_tests)
    enable_testing()
    add_test(NAME phase3_tests COMMAND phase3_tests)
    set_tests_properties(phase3_tests PROPERTIES TIMEOUT 600)
endif()

if(DROGON_BUILD_GRAPHQL AND DROGON_BUILD_MEDIA AND DROGON_BUILD_MCP)
    file(GLOB _phase_b42_test_sources CONFIGURE_DEPENDS
         ${PROJECT_SOURCE_DIR}/phase3_tests/phase_b42_m*_tests.cc)
    foreach(_phase_b42_test_source IN LISTS _phase_b42_test_sources)
        get_filename_component(_phase_b42_test_name ${_phase_b42_test_source} NAME_WE)
        add_executable(${_phase_b42_test_name} ${_phase_b42_test_source})
        if(_phase_b42_test_name STREQUAL "phase_b42_m2_tests")
            target_compile_definitions(${_phase_b42_test_name}
                                       PRIVATE PHASE_B42_M2_STANDALONE_MAIN)
        endif()
        target_link_libraries(${_phase_b42_test_name} PRIVATE ${PROJECT_NAME})
        set_property(TARGET ${_phase_b42_test_name} PROPERTY CXX_STANDARD ${DROGON_CXX_STANDARD})
        set_property(TARGET ${_phase_b42_test_name} PROPERTY CXX_STANDARD_REQUIRED ON)
        set_property(TARGET ${_phase_b42_test_name} PROPERTY CXX_EXTENSIONS OFF)
        drogon_apply_strict_warnings(${_phase_b42_test_name})
        enable_testing()
        add_test(NAME ${_phase_b42_test_name} COMMAND ${_phase_b42_test_name})
        set_tests_properties(${_phase_b42_test_name} PROPERTIES TIMEOUT 600)
    endforeach()
endif()

file(GLOB _phase_ub_test_sources CONFIGURE_DEPENDS
     ${PROJECT_SOURCE_DIR}/phase3_tests/phase_ub*_tests.cc)
foreach(_phase_ub_test_source IN LISTS _phase_ub_test_sources)
    get_filename_component(_phase_ub_test_name ${_phase_ub_test_source} NAME_WE)
    add_executable(${_phase_ub_test_name} ${_phase_ub_test_source})
    target_link_libraries(${_phase_ub_test_name} PRIVATE ${PROJECT_NAME})
    set_property(TARGET ${_phase_ub_test_name} PROPERTY CXX_STANDARD ${DROGON_CXX_STANDARD})
    set_property(TARGET ${_phase_ub_test_name} PROPERTY CXX_STANDARD_REQUIRED ON)
    set_property(TARGET ${_phase_ub_test_name} PROPERTY CXX_EXTENSIONS OFF)
    drogon_apply_strict_warnings(${_phase_ub_test_name})
    enable_testing()
    # phase_ub14_grpc/kafka tests compile to no-op stubs unless the feature
    # deps are present (the USE_GRPC/USE_KAFKA add_definitions above); do not
    # register them as green-but-empty tests in that case.
    set(_phase_ub_test_runs TRUE)
    if(_phase_ub_test_name STREQUAL "phase_ub14_grpc_tests" AND
       NOT (DROGON_BUILD_GRPC AND GRPCPP_FOUND AND PROTOBUF_FOUND))
        set(_phase_ub_test_runs FALSE)
    elseif(_phase_ub_test_name STREQUAL "phase_ub14_kafka_tests" AND
           NOT (BUILD_KAFKA AND RDKAFKA_FOUND))
        set(_phase_ub_test_runs FALSE)
    endif()
    if(_phase_ub_test_runs)
        add_test(NAME ${_phase_ub_test_name} COMMAND ${_phase_ub_test_name})
        set_tests_properties(${_phase_ub_test_name} PROPERTIES TIMEOUT 600)
    else()
        message(STATUS "ctest: skipping ${_phase_ub_test_name} (feature deps absent; the binary would run zero assertions)")
    endif()
endforeach()

if(DROGON_BUILD_BENCHMARKS AND
   DROGON_CINATRA_DIR AND
   EXISTS ${DROGON_CINATRA_DIR}/include/cinatra.hpp)
    # Optional cinatra comparison server; point DROGON_CINATRA_DIR at a
    # cinatra checkout (with its iguana submodule).
    add_executable(cinatra_bench_server benchmarks/cinatra_server.cc)
    target_compile_features(cinatra_bench_server PRIVATE cxx_std_20)
    target_compile_definitions(cinatra_bench_server PRIVATE
        ASIO_STANDALONE ASYNC_SIMPLE_HAS_NOT_AIO CINATRA_ENABLE_SSL)
    target_include_directories(cinatra_bench_server PRIVATE
        ${DROGON_CINATRA_DIR}/include
        ${DROGON_CINATRA_DIR}/include/cinatra
        ${DROGON_CINATRA_DIR}/iguana)
    find_package(Threads REQUIRED)
    find_package(OpenSSL REQUIRED)
    find_package(ZLIB REQUIRED)
    target_link_libraries(cinatra_bench_server PRIVATE
        Threads::Threads OpenSSL::SSL OpenSSL::Crypto ZLIB::ZLIB)
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        # cinatra's own workaround for GCC's coroutine SLP codegen.
        target_compile_options(cinatra_bench_server PRIVATE -fno-tree-slp-vectorize)
    endif()
    if(DROGON_PERF_NATIVE AND NOT MSVC)
        target_compile_options(cinatra_bench_server PRIVATE -march=native -O3)
    endif()
    if(DROGON_LTO)
        if(CMAKE_CXX_COMPILER_ID MATCHES Clang)
            target_compile_options(cinatra_bench_server PRIVATE -flto=thin)
            target_link_options(cinatra_bench_server PRIVATE -flto=thin)
        else()
            set_property(TARGET cinatra_bench_server PROPERTY
                         INTERPROCEDURAL_OPTIMIZATION TRUE)
        endif()
    endif()
endif()

if(DROGON_BUILD_BENCHMARKS AND
   EXISTS ${PROJECT_SOURCE_DIR}/benchmarks/ultrantor_bench_server.cc)
    add_executable(ultrantor_bench_server benchmarks/ultrantor_bench_server.cc)
    target_link_libraries(ultrantor_bench_server PRIVATE ultrantor)
    set_target_properties(ultrantor_bench_server PROPERTIES
        CXX_STANDARD ${DROGON_CXX_STANDARD}
        CXX_STANDARD_REQUIRED ON
        CXX_EXTENSIONS OFF)
    if(DROGON_PERF_NATIVE AND NOT MSVC)
        target_compile_options(ultrantor_bench_server PRIVATE -march=native -O3)
    endif()
    if(DROGON_LTO)
        if(CMAKE_CXX_COMPILER_ID MATCHES Clang)
            target_compile_options(ultrantor_bench_server PRIVATE -flto=thin)
            target_link_options(ultrantor_bench_server PRIVATE -flto=thin)
        else()
            set_property(TARGET ultrantor_bench_server PROPERTY
                         INTERPROCEDURAL_OPTIMIZATION TRUE)
        endif()
    endif()
    if(DROGON_USE_MIMALLOC)
        find_library(ULTRANTOR_BENCH_MIMALLOC_LIB NAMES mimalloc)
        if(ULTRANTOR_BENCH_MIMALLOC_LIB)
            target_link_libraries(ultrantor_bench_server PRIVATE
                                  ${ULTRANTOR_BENCH_MIMALLOC_LIB})
        endif()
        unset(ULTRANTOR_BENCH_MIMALLOC_LIB)
    endif()
endif()

if(DROGON_BUILD_BENCHMARKS AND
   EXISTS ${PROJECT_SOURCE_DIR}/benchmarks/bench_server.cc)
    add_executable(drogon_bench_server benchmarks/bench_server.cc)
    target_link_libraries(drogon_bench_server PRIVATE ${PROJECT_NAME})
    set_target_properties(drogon_bench_server PROPERTIES
        CXX_STANDARD ${DROGON_CXX_STANDARD}
        CXX_STANDARD_REQUIRED ON
        CXX_EXTENSIONS OFF)
    # DROGON_PERF_NATIVE/LTO above only cover the library targets
    # (_drogon_flag_targets); the benchmark server must get the same codegen
    # or CI comparisons mix native/non-native builds.
    if(DROGON_PERF_NATIVE AND NOT MSVC)
        target_compile_options(drogon_bench_server PRIVATE -march=native -O3)
    endif()
    if(DROGON_LTO)
        if(CMAKE_CXX_COMPILER_ID MATCHES Clang)
            target_compile_options(drogon_bench_server PRIVATE -flto=thin)
            target_link_options(drogon_bench_server PRIVATE -flto=thin)
        else()
            set_property(TARGET drogon_bench_server PROPERTY
                         INTERPROCEDURAL_OPTIMIZATION TRUE)
        endif()
    endif()
endif()

if(DROGON_BUILD_FUZZ AND
   EXISTS ${PROJECT_SOURCE_DIR}/benchmarks/fuzz/CMakeLists.txt)
    add_subdirectory(benchmarks/fuzz)
endif()

if(DROGON_BUILD_EXAMPLES AND
   EXISTS ${PROJECT_SOURCE_DIR}/examples/CMakeLists.txt)
    add_subdirectory(examples)
endif()

if (COZ_PROFILING)
    # ---- Findcoz-profiler (formerly cmake_modules/Findcoz-profiler.cmake) ----
    find_path(COZ_INCLUDE_DIRS NAMES coz.h)

    find_library(COZ_LIBRARIES NAMES coz PATH_SUFFIXES coz-profiler)

    find_package_handle_standard_args(coz-profiler
                                      DEFAULT_MSG
                                      COZ_LIBRARIES
                                      COZ_INCLUDE_DIRS)

    if(coz-profiler_FOUND)
      add_library(coz::coz INTERFACE IMPORTED)
      set_target_properties(coz::coz
                            PROPERTIES INTERFACE_INCLUDE_DIRECTORIES
                                       ${COZ_INCLUDE_DIRS}
                                       INTERFACE_LINK_LIBRARIES
                                       ${COZ_LIBRARIES})
    else(coz-profiler_FOUND)
      set(COZ_LIBRARIES)
      set(COZ_INCLUDE_DIRS)
      message(FATAL_ERROR "Could NOT find coz-profiler (COZ_PROFILING is ON)")
    endif(coz-profiler_FOUND)

    mark_as_advanced(COZ_INCLUDE_DIRS COZ_LIBRARIES)
    target_compile_definitions(${PROJECT_NAME} PRIVATE COZ_PROFILING=1)
    target_include_directories(${PROJECT_NAME} PUBLIC ${COZ_INCLUDE_DIRS})
    target_link_libraries(${PROJECT_NAME} PRIVATE coz::coz)
endif (COZ_PROFILING)

if (BUILD_ORM)
    set(DROGON_SOURCES
        ${DROGON_SOURCES}
        lib/orm_lib/src/ArrayParser.cc
        lib/orm_lib/src/Criteria.cc
        lib/orm_lib/src/DbClient.cc
        lib/orm_lib/src/DbClientImpl.cc
        lib/orm_lib/src/DbClientLockFree.cc
        lib/orm_lib/src/DbRouting.cc
        lib/orm_lib/src/QueryCache.cc
        lib/orm_lib/src/DbConnection.cc
        lib/orm_lib/src/DbListener.cc
        lib/orm_lib/src/Exception.cc
        lib/orm_lib/src/Field.cc
        lib/orm_lib/src/Result.cc
        lib/orm_lib/src/Row.cc
        lib/orm_lib/src/SqlBinder.cc
        lib/orm_lib/src/TransactionImpl.cc
        lib/orm_lib/src/RestfulController.cc)
endif (BUILD_ORM)
set(DROGON_HEADERS
    lib/inc/drogon/Attribute.h
    lib/inc/drogon/CacheMap.h
    lib/inc/drogon/Cookie.h
    lib/inc/drogon/DrClassMap.h
    lib/inc/drogon/DrObject.h
    lib/inc/drogon/DrTemplate.h
    lib/inc/drogon/DrTemplateBase.h
    lib/inc/drogon/HttpAppFramework.h
    lib/inc/drogon/DynamicConfig.h
    lib/inc/drogon/JsonValue.h
    lib/inc/drogon/HttpBinder.h
    lib/inc/drogon/HttpClient.h
    lib/inc/drogon/HttpController.h
    lib/inc/drogon/HttpFilter.h
    lib/inc/drogon/HttpMiddleware.h
    lib/inc/drogon/HttpRequest.h
    lib/inc/drogon/RequestStream.h
    lib/inc/drogon/HttpResponse.h
    lib/inc/drogon/HttpSimpleController.h
    lib/inc/drogon/HttpTypes.h
    lib/inc/drogon/HttpViewData.h
    lib/inc/drogon/IntranetIpFilter.h
    lib/inc/drogon/IOThreadStorage.h
    lib/inc/drogon/LocalHostFilter.h
    lib/inc/drogon/MultiPart.h
    lib/inc/drogon/NotFound.h
    lib/inc/drogon/Session.h
    lib/inc/drogon/UploadFile.h
    lib/inc/drogon/WebSocketClient.h
    lib/inc/drogon/WebSocketConnection.h
    lib/inc/drogon/WebSocketController.h
    lib/inc/drogon/drogon.h
    ${CMAKE_CURRENT_BINARY_DIR}/lib/inc/drogon/version.h
    lib/inc/drogon/drogon_callbacks.h
    lib/inc/drogon/PubSubService.h
    lib/inc/drogon/drogon_test.h
    lib/inc/drogon/RateLimiter.h
    ${CMAKE_CURRENT_BINARY_DIR}/exports/drogon/exports.h)
set(private_headers
    ${private_headers}
    lib/src/DbClientManager.h
    lib/orm_lib/src/DbClientImpl.h
    lib/orm_lib/src/DbConnection.h
    lib/orm_lib/src/ResultImpl.h
    lib/orm_lib/src/TransactionImpl.h)
if (pg_FOUND OR DROGON_FOUND_MYSQL OR DROGON_FOUND_SQLite3)
    set(DROGON_SOURCES
        ${DROGON_SOURCES}
        lib/orm_lib/src/DbClientManager.cc)
else (pg_FOUND OR DROGON_FOUND_MYSQL OR DROGON_FOUND_SQLite3)
    set(DROGON_SOURCES
        ${DROGON_SOURCES}
        lib/src/DbClientManagerSkipped.cc)
endif (pg_FOUND OR DROGON_FOUND_MYSQL OR DROGON_FOUND_SQLite3)

set_target_properties(${PROJECT_NAME}
    PROPERTIES CXX_STANDARD ${DROGON_CXX_STANDARD})
set_target_properties(${PROJECT_NAME} PROPERTIES CXX_STANDARD_REQUIRED ON)
set_target_properties(${PROJECT_NAME} PROPERTIES CXX_EXTENSIONS OFF)
set_target_properties(${PROJECT_NAME} PROPERTIES EXPORT_NAME Drogon)

if (pg_FOUND OR DROGON_FOUND_MYSQL OR DROGON_FOUND_SQLite3)
    if (pg_FOUND)
        option(USE_POSTGRESQL "Enable PostgreSQL" ON)
    else (pg_FOUND)
        option(USE_POSTGRESQL "Disable PostgreSQL" OFF)
    endif (pg_FOUND)

    if (DROGON_FOUND_MYSQL)
        option(USE_MYSQL "Enable Mysql" ON)
    else (DROGON_FOUND_MYSQL)
        option(USE_MYSQL "Disable Mysql" OFF)
    endif (DROGON_FOUND_MYSQL)

    if (DROGON_FOUND_SQLite3)
        option(USE_SQLITE3 "Enable Sqlite3" ON)
    else (DROGON_FOUND_SQLite3)
        option(USE_SQLITE3 "Disable Sqlite3" OFF)
    endif (DROGON_FOUND_SQLite3)
endif (pg_FOUND OR DROGON_FOUND_MYSQL OR DROGON_FOUND_SQLite3)

get_filename_component(COMPILER_COMMAND ${CMAKE_CXX_COMPILER} NAME)
set(COMPILER_ID ${CMAKE_CXX_COMPILER_ID})

if (CMAKE_BUILD_TYPE)
    string(TOLOWER ${CMAKE_BUILD_TYPE} _type)
    if (_type STREQUAL release)
        set(COMPILATION_FLAGS "${CMAKE_CXX_FLAGS_RELEASE} -std=c++")
    elseif (_type STREQUAL debug)
        set(COMPILATION_FLAGS "${CMAKE_CXX_FLAGS_DEBUG} -std=c++")
    else ()
        set(COMPILATION_FLAGS "-std=c++")
    endif ()
else (CMAKE_BUILD_TYPE)
    set(COMPILATION_FLAGS "-std=c++")
endif (CMAKE_BUILD_TYPE)

list(APPEND INCLUDE_DIRS_FOR_DYNAMIC_VIEW
    "${CMAKE_INSTALL_PREFIX}/${INSTALL_INCLUDE_DIR}")
list(REMOVE_DUPLICATES INCLUDE_DIRS_FOR_DYNAMIC_VIEW)
set(INS_STRING "")
foreach (loop_var ${INCLUDE_DIRS_FOR_DYNAMIC_VIEW})
    set(INS_STRING "${INS_STRING} -I${loop_var}")
endforeach (loop_var)

set(INCLUDING_DIRS ${INS_STRING})

# config.h template (formerly cmake/templates/config.h.in), now inline.
file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}${CMAKE_FILES_DIRECTORY}/drogon")
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}${CMAKE_FILES_DIRECTORY}/drogon/config.h.in" [[
#pragma once

#cmakedefine01 USE_POSTGRESQL
#cmakedefine01 LIBPQ_SUPPORTS_BATCH_MODE
#cmakedefine01 USE_MYSQL
#cmakedefine01 USE_SQLITE3
#cmakedefine01 HAS_STD_FILESYSTEM_PATH
#cmakedefine OpenSSL_FOUND
#cmakedefine Boost_FOUND

#cmakedefine COMPILATION_FLAGS "@COMPILATION_FLAGS@@DROGON_CXX_STANDARD@"
#cmakedefine COMPILER_COMMAND "@COMPILER_COMMAND@"
#cmakedefine COMPILER_ID "@COMPILER_ID@"

#cmakedefine INCLUDING_DIRS "@INCLUDING_DIRS@"
]])
file(MAKE_DIRECTORY "${PROJECT_BINARY_DIR}/drogon")
configure_file("${CMAKE_CURRENT_BINARY_DIR}${CMAKE_FILES_DIRECTORY}/drogon/config.h.in"
    ${PROJECT_BINARY_DIR}/drogon/config.h @ONLY)
install(TARGETS ${PROJECT_NAME}
    EXPORT DrogonTargets
    RUNTIME DESTINATION "${INSTALL_BIN_DIR}" COMPONENT bin
    ARCHIVE DESTINATION "${INSTALL_LIB_DIR}" COMPONENT lib
    LIBRARY DESTINATION "${INSTALL_LIB_DIR}" COMPONENT lib)
foreach(_drogon_extra_header lib/inc/drogon/Sse.h lib/inc/drogon/Transport.h)
    if(EXISTS ${PROJECT_SOURCE_DIR}/${_drogon_extra_header})
        set(DROGON_HEADERS ${DROGON_HEADERS} ${_drogon_extra_header})
    endif()
endforeach()
unset(_drogon_extra_header)
file(GLOB _drogon_s3_headers CONFIGURE_DEPENDS
     ${PROJECT_SOURCE_DIR}/lib/inc/drogon/s3/*.h)
if(DROGON_BUILD_S3 AND _drogon_s3_headers)
    install(FILES ${_drogon_s3_headers}
            DESTINATION ${INSTALL_INCLUDE_DIR}/drogon/s3)
endif()
file(GLOB _drogon_security_headers CONFIGURE_DEPENDS
     ${PROJECT_SOURCE_DIR}/lib/inc/drogon/security/*.h)
if(_drogon_security_headers)
    install(FILES ${_drogon_security_headers}
            DESTINATION ${INSTALL_INCLUDE_DIR}/drogon/security)
endif()
file(GLOB _drogon_smtp_headers CONFIGURE_DEPENDS
     ${PROJECT_SOURCE_DIR}/lib/inc/drogon/smtp/*.h)
if(_drogon_smtp_headers)
    install(FILES ${_drogon_smtp_headers}
            DESTINATION ${INSTALL_INCLUDE_DIR}/drogon/smtp)
endif()
file(GLOB _drogon_jobs_headers CONFIGURE_DEPENDS
     ${PROJECT_SOURCE_DIR}/lib/inc/drogon/jobs/*.h)
if(_drogon_jobs_headers)
    install(FILES ${_drogon_jobs_headers}
            DESTINATION ${INSTALL_INCLUDE_DIR}/drogon/jobs)
endif()
file(GLOB _drogon_graphql_headers CONFIGURE_DEPENDS
     ${PROJECT_SOURCE_DIR}/lib/inc/drogon/graphql/*.h)
if(DROGON_BUILD_GRAPHQL AND _drogon_graphql_headers)
    install(FILES ${_drogon_graphql_headers}
            DESTINATION ${INSTALL_INCLUDE_DIR}/drogon/graphql)
endif()

install(FILES ${DROGON_HEADERS} DESTINATION ${INSTALL_INCLUDE_DIR}/drogon)

set(ORM_HEADERS
    lib/orm_lib/inc/drogon/orm/ArrayParser.h
    lib/orm_lib/inc/drogon/orm/BaseBuilder.h
    lib/orm_lib/inc/drogon/orm/Criteria.h
    lib/orm_lib/inc/drogon/orm/DbClient.h
    lib/orm_lib/inc/drogon/orm/DbConfig.h
    lib/orm_lib/inc/drogon/orm/DbListener.h
    lib/orm_lib/inc/drogon/orm/DbTypes.h
    lib/orm_lib/inc/drogon/orm/DeadlineQuery.h
    lib/orm_lib/inc/drogon/orm/Exception.h
    lib/orm_lib/inc/drogon/orm/QueryDeadline.h
    lib/orm_lib/inc/drogon/orm/Field.h
    lib/orm_lib/inc/drogon/orm/FilterBuilder.h
    lib/orm_lib/inc/drogon/orm/QueryBuilder.h
    lib/orm_lib/inc/drogon/orm/TransformBuilder.h
    lib/orm_lib/inc/drogon/orm/FunctionTraits.h
    lib/orm_lib/inc/drogon/orm/Mapper.h
    lib/orm_lib/inc/drogon/orm/CoroMapper.h
    lib/orm_lib/inc/drogon/orm/Result.h
    lib/orm_lib/inc/drogon/orm/ResultIterator.h
    lib/orm_lib/inc/drogon/orm/Row.h
    lib/orm_lib/inc/drogon/orm/RowIterator.h
    lib/orm_lib/inc/drogon/orm/SqlBinder.h
    lib/orm_lib/inc/drogon/orm/Migrations.h
    lib/orm_lib/inc/drogon/orm/DbRouting.h
    lib/orm_lib/inc/drogon/orm/QueryCache.h
    lib/orm_lib/inc/drogon/orm/PgVector.h
    lib/orm_lib/inc/drogon/orm/RestfulController.h)
install(FILES ${ORM_HEADERS} DESTINATION ${INSTALL_INCLUDE_DIR}/drogon/orm)

set(NOSQL_HEADERS
    lib/orm_lib/nosql_lib/redis/inc/drogon/nosql/RedisClient.h
    lib/orm_lib/nosql_lib/redis/inc/drogon/nosql/RedisResult.h
    lib/orm_lib/nosql_lib/redis/inc/drogon/nosql/RedisSubscriber.h
    lib/orm_lib/nosql_lib/redis/inc/drogon/nosql/RedisException.h
    lib/orm_lib/nosql_lib/redis/inc/drogon/nosql/RedisClusterClient.h
    lib/orm_lib/nosql_lib/redis/inc/drogon/nosql/RedisSentinelClient.h
    lib/orm_lib/nosql_lib/mongodb/inc/drogon/nosql/MongoClient.h
    lib/orm_lib/nosql_lib/mongodb/inc/drogon/nosql/MongoResult.h
    lib/orm_lib/nosql_lib/mongodb/inc/drogon/nosql/MongoException.h
    lib/orm_lib/nosql_lib/kafka/inc/drogon/nosql/KafkaProducer.h
    lib/orm_lib/nosql_lib/kafka/inc/drogon/nosql/KafkaConsumer.h
    lib/orm_lib/nosql_lib/kafka/inc/drogon/nosql/KafkaResult.h
    lib/orm_lib/nosql_lib/kafka/inc/drogon/nosql/KafkaException.h
    lib/orm_lib/nosql_lib/rabbitmq/inc/drogon/nosql/RabbitProducer.h
    lib/orm_lib/nosql_lib/rabbitmq/inc/drogon/nosql/RabbitConsumer.h
    lib/orm_lib/nosql_lib/rabbitmq/inc/drogon/nosql/RabbitResult.h
    lib/orm_lib/nosql_lib/rabbitmq/inc/drogon/nosql/RabbitException.h
    lib/orm_lib/nosql_lib/clickhouse/inc/drogon/nosql/ClickHouseClient.h
    lib/orm_lib/nosql_lib/clickhouse/inc/drogon/nosql/ClickHouseResult.h
    lib/orm_lib/nosql_lib/clickhouse/inc/drogon/nosql/ClickHouseException.h
    lib/orm_lib/nosql_lib/elasticsearch/inc/drogon/nosql/ElasticsearchClient.h
    lib/orm_lib/nosql_lib/elasticsearch/inc/drogon/nosql/ElasticsearchResult.h
    lib/orm_lib/nosql_lib/elasticsearch/inc/drogon/nosql/ElasticsearchException.h
    lib/orm_lib/nosql_lib/meilisearch/inc/drogon/nosql/MeilisearchClient.h
    lib/orm_lib/nosql_lib/meilisearch/inc/drogon/nosql/MeilisearchResult.h
    lib/orm_lib/nosql_lib/meilisearch/inc/drogon/nosql/MeilisearchException.h
    lib/orm_lib/nosql_lib/qdrant/inc/drogon/nosql/QdrantClient.h
    lib/orm_lib/nosql_lib/qdrant/inc/drogon/nosql/QdrantResult.h
    lib/orm_lib/nosql_lib/qdrant/inc/drogon/nosql/QdrantException.h
    lib/orm_lib/nosql_lib/milvus/inc/drogon/nosql/MilvusClient.h
    lib/orm_lib/nosql_lib/milvus/inc/drogon/nosql/MilvusResult.h
    lib/orm_lib/nosql_lib/milvus/inc/drogon/nosql/MilvusException.h)
install(FILES ${NOSQL_HEADERS} DESTINATION ${INSTALL_INCLUDE_DIR}/drogon/nosql)

set(DROGON_UTIL_HEADERS
    lib/inc/drogon/utils/coroutine.h
    lib/inc/drogon/utils/FunctionTraits.h
    lib/inc/drogon/utils/HttpConstraint.h
    lib/inc/drogon/utils/OStringStream.h
    lib/inc/drogon/utils/PasswordHash.h
    lib/inc/drogon/utils/Arena.h
    lib/inc/drogon/utils/DistLock.h
    lib/inc/drogon/utils/LruCache.h
    lib/inc/drogon/utils/Utilities.h
    lib/inc/drogon/utils/Deadline.h
    lib/inc/drogon/utils/RcuVariable.h
    lib/inc/drogon/utils/CircuitBreaker.h
    lib/inc/drogon/utils/Resilience.h
    lib/inc/drogon/utils/BlockingDetector.h
    lib/inc/drogon/utils/Clock.h
    lib/inc/drogon/utils/JsonSerialize.h
    lib/inc/drogon/utils/JsonBinding.h
    lib/inc/drogon/utils/SchemaValidator.h
    lib/inc/drogon/utils/AsyncFile.h
    lib/inc/drogon/utils/PeriodicTask.h
    lib/inc/drogon/utils/OpenApiGenerator.h
    lib/inc/drogon/utils/monitoring.h)
install(FILES ${DROGON_UTIL_HEADERS}
    DESTINATION ${INSTALL_INCLUDE_DIR}/drogon/utils)

set(DROGON_MONITORING_HEADERS
    lib/inc/drogon/utils/monitoring/Counter.h
    lib/inc/drogon/utils/monitoring/Metric.h
    lib/inc/drogon/utils/monitoring/Registry.h
    lib/inc/drogon/utils/monitoring/Collector.h
    lib/inc/drogon/utils/monitoring/Sample.h
    lib/inc/drogon/utils/monitoring/Gauge.h
    lib/inc/drogon/utils/monitoring/Histogram.h
    lib/inc/drogon/utils/monitoring/StopWatch.h)

install(FILES ${DROGON_MONITORING_HEADERS}
    DESTINATION ${INSTALL_INCLUDE_DIR}/drogon/utils/monitoring)

set(DROGON_PLUGIN_HEADERS
    lib/inc/drogon/plugins/Plugin.h
    lib/inc/drogon/plugins/Redirector.h
    lib/inc/drogon/plugins/SecureSSLRedirector.h
    lib/inc/drogon/plugins/AccessLogger.h
    lib/inc/drogon/plugins/RealIpResolver.h
    lib/inc/drogon/plugins/Hodor.h
    lib/inc/drogon/plugins/SlashRemover.h
    lib/inc/drogon/plugins/GlobalFilters.h
    lib/inc/drogon/plugins/PromExporter.h
    lib/inc/drogon/plugins/HealthCheck.h
    lib/inc/drogon/plugins/Tracing.h
    lib/inc/drogon/plugins/Cors.h
    lib/inc/drogon/plugins/SecurityHeaders.h
    lib/inc/drogon/plugins/HeaderPropagator.h
    lib/inc/drogon/plugins/ExceptionHandler.h
    lib/inc/drogon/plugins/OtlpExporter.h
    lib/inc/drogon/plugins/Alerting.h
    lib/inc/drogon/plugins/ErrorInjection.h
    lib/inc/drogon/plugins/CongestionControl.h
    lib/inc/drogon/plugins/DevTools.h
    lib/inc/drogon/plugins/SqlTimingHook.h)
if(EXISTS ${PROJECT_SOURCE_DIR}/lib/inc/drogon/plugins/WasmPlugin.h)
    set(DROGON_PLUGIN_HEADERS
        ${DROGON_PLUGIN_HEADERS}
        lib/inc/drogon/plugins/WasmPlugin.h)
endif()
file(GLOB _drogon_security_plugin_headers CONFIGURE_DEPENDS
     ${PROJECT_SOURCE_DIR}/lib/inc/drogon/plugins/*Jwt*.h
     ${PROJECT_SOURCE_DIR}/lib/inc/drogon/plugins/*Csrf*.h
     ${PROJECT_SOURCE_DIR}/lib/inc/drogon/plugins/*Rbac*.h
     ${PROJECT_SOURCE_DIR}/lib/inc/drogon/plugins/*Idempotency*.h)
if(_drogon_security_plugin_headers)
    set(DROGON_PLUGIN_HEADERS
        ${DROGON_PLUGIN_HEADERS}
        ${_drogon_security_plugin_headers})
endif()

install(FILES ${DROGON_PLUGIN_HEADERS}
    DESTINATION ${INSTALL_INCLUDE_DIR}/drogon/plugins)
file(GLOB _drogon_media_headers CONFIGURE_DEPENDS
     ${PROJECT_SOURCE_DIR}/lib/inc/drogon/media/*.h)
if(DROGON_BUILD_MEDIA AND _drogon_media_headers)
    install(FILES ${_drogon_media_headers}
            DESTINATION ${INSTALL_INCLUDE_DIR}/drogon/media)
endif()
file(GLOB _drogon_notify_headers CONFIGURE_DEPENDS
     ${PROJECT_SOURCE_DIR}/lib/inc/drogon/notify/*.h)
if(_drogon_notify_headers)
    install(FILES ${_drogon_notify_headers}
            DESTINATION ${INSTALL_INCLUDE_DIR}/drogon/notify)
endif()
if(EXISTS ${PROJECT_SOURCE_DIR}/lib/inc/drogon/discovery/Discovery.h)
    install(FILES ${PROJECT_SOURCE_DIR}/lib/inc/drogon/discovery/Discovery.h
            DESTINATION ${INSTALL_INCLUDE_DIR}/drogon/discovery)
endif()
if(EXISTS ${PROJECT_SOURCE_DIR}/lib/inc/drogon/wasm/WasmRuntime.h)
    install(FILES ${PROJECT_SOURCE_DIR}/lib/inc/drogon/wasm/WasmRuntime.h
            DESTINATION ${INSTALL_INCLUDE_DIR}/drogon/wasm)
endif()
if(DROGON_BUILD_AI AND EXISTS ${PROJECT_SOURCE_DIR}/lib/inc/drogon/ai/LlmGateway.h)
    install(FILES ${PROJECT_SOURCE_DIR}/lib/inc/drogon/ai/LlmGateway.h
            DESTINATION ${INSTALL_INCLUDE_DIR}/drogon/ai)
endif()
if(DROGON_BUILD_MCP AND EXISTS ${PROJECT_SOURCE_DIR}/lib/inc/drogon/mcp/McpClient.h)
    install(FILES ${PROJECT_SOURCE_DIR}/lib/inc/drogon/mcp/McpClient.h
            DESTINATION ${INSTALL_INCLUDE_DIR}/drogon/mcp)
endif()
if(DROGON_BUILD_MCP AND EXISTS ${PROJECT_SOURCE_DIR}/lib/inc/drogon/mcp/McpServer.h)
    install(FILES ${PROJECT_SOURCE_DIR}/lib/inc/drogon/mcp/McpServer.h
            DESTINATION ${INSTALL_INCLUDE_DIR}/drogon/mcp)
endif()
if(DROGON_BUILD_MCP AND EXISTS ${PROJECT_SOURCE_DIR}/lib/inc/drogon/mcp/McpProcessTransport.h)
    install(FILES ${PROJECT_SOURCE_DIR}/lib/inc/drogon/mcp/McpProcessTransport.h
            DESTINATION ${INSTALL_INCLUDE_DIR}/drogon/mcp)
endif()

target_sources(${PROJECT_NAME} PRIVATE
               ${DROGON_SOURCES}
               ${private_headers}
               ${DROGON_HEADERS}
               ${ORM_HEADERS}
               ${DROGON_UTIL_HEADERS}
               ${DROGON_PLUGIN_HEADERS}
               ${NOSQL_HEADERS}
               ${_drogon_s3_headers}
               ${_drogon_security_headers}
               ${DROGON_MONITORING_HEADERS})

source_group("Public API"
    FILES
    ${DROGON_HEADERS}
    ${ORM_HEADERS}
    ${DROGON_UTIL_HEADERS}
    ${DROGON_PLUGIN_HEADERS}
    ${NOSQL_HEADERS}
    ${DROGON_MONITORING_HEADERS})
source_group("Private Headers"
             FILES
             ${private_headers})
include(CMakePackageConfigHelpers)
file(MAKE_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}${CMAKE_FILES_DIRECTORY})
# The package config template lives inline here (single-file project). The
# helper Find modules it used to ship are inlined into this file instead, so
# the installed config no longer needs them next to it.
file(WRITE ${CMAKE_CURRENT_BINARY_DIR}${CMAKE_FILES_DIRECTORY}/DrogonConfig.cmake.in
[=[
@PACKAGE_INIT@

include(CMakeFindDependencyMacro)

find_dependency(Ultrantor REQUIRED)
if(@GRPCPP_FOUND@ AND @PROTOBUF_FOUND@)
find_package(PkgConfig REQUIRED)
pkg_check_modules(GRPCPP REQUIRED IMPORTED_TARGET grpc++)
pkg_check_modules(PROTOBUF REQUIRED IMPORTED_TARGET protobuf)
endif()
if(@MONGOC_FOUND@)
find_package(PkgConfig REQUIRED)
pkg_check_modules(MONGOC REQUIRED IMPORTED_TARGET libmongoc-1.0)
endif()
if(@RDKAFKA_FOUND@)
find_package(PkgConfig REQUIRED)
pkg_check_modules(RDKAFKA REQUIRED IMPORTED_TARGET rdkafka)
endif()
if(@RABBITMQ_FOUND@)
find_package(PkgConfig REQUIRED)
pkg_check_modules(RABBITMQ REQUIRED IMPORTED_TARGET librabbitmq)
endif()
if(@NGHTTP2_FOUND@)
find_package(PkgConfig REQUIRED)
pkg_check_modules(NGHTTP2 REQUIRED IMPORTED_TARGET libnghttp2)
endif()
if(@DROGON_USE_BOOST_UUID@)
    find_dependency(boost_uuid REQUIRED CONFIG)
elseif(NOT ${CMAKE_SYSTEM_NAME} STREQUAL "FreeBSD"
   AND NOT ${CMAKE_SYSTEM_NAME} STREQUAL "OpenBSD"
   AND NOT WIN32)
    find_package(UUID)
endif()
find_dependency(ZLIB REQUIRED)
# drogon links OpenSSL::Crypto (PRIVATE; exported as $<LINK_ONLY:...> for the
# default static build) and, with USE_SPDLOG=ON, PUBLIC spdlog::spdlog_header_only.
# Consumers must resolve these imported targets, so find them here.
find_dependency(OpenSSL REQUIRED)
if(@USE_SPDLOG@)
    find_dependency(spdlog CONFIG REQUIRED)
endif()
if(@pg_FOUND@)
find_package(pg)
endif()
if(@SQLite3_FOUND@)
find_package(SQLite3)
endif()
if(@MySQL_FOUND@)
find_package(MySQL)
endif()
if(@Brotli_FOUND@)
find_package(Brotli)
endif()
if(@ZSTD_FOUND@)
find_package(ZSTD)
endif()
if(@COZ-PROFILER_FOUND@)
find_package(coz-profiler)
endif()
if(@Hiredis_FOUND@)
find_package(Hiredis)
endif()
if(@yaml-cpp_FOUND@)
find_dependency(yaml-cpp)
endif()
if(@BUILD_SHARED_LIBS@)
find_dependency(Threads)
endif()
if(@HAS_STD_FILESYSTEM_PATH@ AND NOT TARGET std::filesystem)
add_library(std::filesystem INTERFACE IMPORTED)
set_property(TARGET std::filesystem APPEND PROPERTY INTERFACE_COMPILE_FEATURES cxx_std_17)
endif()

get_filename_component(DROGON_CMAKE_DIR "${CMAKE_CURRENT_LIST_FILE}" PATH)
if(NOT TARGET Drogon::Drogon)
  include("${DROGON_CMAKE_DIR}/DrogonTargets.cmake")
endif()

get_target_property(DROGON_INCLUDE_DIRS Drogon::Drogon INTERFACE_INCLUDE_DIRECTORIES)
set(DROGON_LIBRARIES Drogon::Drogon)
set(DROGON_EXECUTABLE drogon_ctl)

# ---- DrogonUtilities (formerly cmake/DrogonUtilities.cmake) ----
if(NOT DEFINED DEFAULT_SOURCE_EXTENSION)
    set(DEFAULT_SOURCE_EXTENSION "cc" CACHE STRING "Default source file extension (e.g., cc, cpp, cxx)")
endif()
if(NOT DEFINED DEFAULT_HEADER_EXTENSION)
    set(DEFAULT_HEADER_EXTENSION "h" CACHE STRING "Default header file extension (e.g., h, hpp, hxx)")
endif()

function(drogon_create_views arg)
  if(ARGC LESS 3)
    message(STATUS "arguments error when calling drogon_create_views")
    return()
  endif()
  file(MAKE_DIRECTORY ${ARGV2})
  file(GLOB_RECURSE SCP_LIST ${ARGV1}/*.csp)
  foreach(cspFile ${SCP_LIST})
    file(RELATIVE_PATH
         inFile
         ${CMAKE_CURRENT_SOURCE_DIR}
         ${cspFile})
    if(ARGC GREATER 3 AND ARGV3)
      string(REPLACE "/"
                     "_"
                     f1
                     ${inFile})
      string(REPLACE "\\"
                     "_"
                     f2
                     ${f1})
      string(REPLACE ".csp"
                     ""
                     outputFile
                     ${f2})
      set(p2ns "")
      if("${ARGV3}" STREQUAL "TRUE")
        set(p2ns "--path-to-namespace")
      endif()
      if ( (ARGC EQUAL 5) AND ( NOT "${ARGV4}" STREQUAL "") )
        string(REPLACE "::" "_" nSpace ${ARGV4})
        set(outputFile "${nSpace}_${outputFile}")
        set(ns -n ${ARGV4})
      else()
        set(ns "")
      endif()
      add_custom_command(OUTPUT ${ARGV2}/${outputFile}.${DEFAULT_HEADER_EXTENSION} ${ARGV2}/${outputFile}.${DEFAULT_SOURCE_EXTENSION}
                         COMMAND drogon_ctl
                                 ARGS
                                 create
                                 view
                                 ${inFile}
                                 ${p2ns}
                                 -o
                                 ${ARGV2}
                                 ${ns}
                         DEPENDS ${cspFile}
                         WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
                         VERBATIM)
      set(VIEWSRC ${VIEWSRC} ${ARGV2}/${outputFile}.${DEFAULT_SOURCE_EXTENSION})
    else()
      get_filename_component(classname ${cspFile} NAME_WE)
      add_custom_command(OUTPUT ${ARGV2}/${classname}.${DEFAULT_HEADER_EXTENSION} ${ARGV2}/${classname}.${DEFAULT_SOURCE_EXTENSION}
                         COMMAND drogon_ctl
                                 ARGS
                                 create
                                 view
                                 ${inFile}
                                 -o
                                 ${ARGV2}
                         DEPENDS ${cspFile}
                         WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
                         VERBATIM)
      set(VIEWSRC ${VIEWSRC} ${ARGV2}/${classname}.${DEFAULT_SOURCE_EXTENSION})
    endif()
  endforeach()
  target_sources(${ARGV0} PRIVATE ${VIEWSRC})
endfunction(drogon_create_views)

function(ParseAndAddDrogonTests target_name)
  file(GLOB _drogon_test_sources CONFIGURE_DEPENDS
       ${CMAKE_CURRENT_SOURCE_DIR}/*.cc
       ${CMAKE_CURRENT_SOURCE_DIR}/*.cpp
       ${CMAKE_CURRENT_SOURCE_DIR}/*.cxx)
  if(NOT _drogon_test_sources)
    message(WARNING
      "ParseAndAddDrogonTests(${target_name}): no test sources found in "
      "${CMAKE_CURRENT_SOURCE_DIR}; no test executable created")
    return()
  endif()
  set(_drogon_test_exe "${target_name}_tests")
  if(NOT TARGET ${_drogon_test_exe})
    add_executable(${_drogon_test_exe} ${_drogon_test_sources})
    if(TARGET Drogon::Drogon)
      target_link_libraries(${_drogon_test_exe} PRIVATE Drogon::Drogon)
    elseif(TARGET drogon)
      target_link_libraries(${_drogon_test_exe} PRIVATE drogon)
    else()
      message(WARNING
        "ParseAndAddDrogonTests(${target_name}): neither Drogon::Drogon "
        "nor drogon target found; ${_drogon_test_exe} created unlinked")
    endif()
  endif()
  enable_testing()
  add_test(NAME ${_drogon_test_exe} COMMAND ${_drogon_test_exe})
endfunction(ParseAndAddDrogonTests)
]=])
configure_package_config_file(
    ${CMAKE_CURRENT_BINARY_DIR}${CMAKE_FILES_DIRECTORY}/DrogonConfig.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}${CMAKE_FILES_DIRECTORY}/DrogonConfig.cmake
    INSTALL_DESTINATION
    ${INSTALL_DROGON_CMAKE_DIR})
write_basic_package_version_file(
    ${CMAKE_CURRENT_BINARY_DIR}/DrogonConfigVersion.cmake
    VERSION ${DROGON_VERSION}
    COMPATIBILITY SameMajorVersion)
install(FILES
    "${CMAKE_CURRENT_BINARY_DIR}${CMAKE_FILES_DIRECTORY}/DrogonConfig.cmake"
    "${CMAKE_CURRENT_BINARY_DIR}/DrogonConfigVersion.cmake"
    DESTINATION "${INSTALL_DROGON_CMAKE_DIR}"
    COMPONENT dev)
install(EXPORT DrogonTargets
    DESTINATION "${INSTALL_DROGON_CMAKE_DIR}"
    NAMESPACE Drogon::
    COMPONENT dev)
find_package(Doxygen OPTIONAL_COMPONENTS dot dia)
if(DOXYGEN_FOUND)
  set(DOXYGEN_PROJECT_BRIEF "C++14/17-based HTTP application framework")
  set(DOXYGEN_OUTPUT_DIRECTORY docs/${PROJECT_NAME})
  set(DOXYGEN_GENERATE_LATEX NO)
  set(DOXYGEN_BUILTIN_STL_SUPPORT YES)
  set(DOXYGEN_USE_MDFILE_AS_MAINPAGE README.md)
  set(DOXYGEN_STRIP_FROM_INC_PATH ${PROJECT_SOURCE_DIR}/lib/inc
                                  ${PROJECT_SOURCE_DIR}/lib/orm_lib/inc
                                  ${CMAKE_CURRENT_BINARY_DIR}/exports)
  set(DOXYGEN_EXAMPLE_PATTERNS *)
  if(WIN32)
    set(DOXYGEN_PREDEFINED _WIN32)
  endif(WIN32)
  doxygen_add_docs(doc_${PROJECT_NAME}
                   README.md
                   README.zh-CN.md
                   README.zh-TW.md
                   ChangeLog.md
                   CONTRIBUTING.md
                   ${DROGON_HEADERS}
                   ${DROGON_UTIL_HEADERS}
                   ${DROGON_PLUGIN_HEADERS}
                   ${ORM_HEADERS}
                   COMMENT "Generate documentation")
  if(NOT TARGET doc)
    add_custom_target(doc)
  endif()
  add_dependencies(doc doc_${PROJECT_NAME})
  if (BUILD_DOC)
    add_dependencies(${PROJECT_NAME} doc_${PROJECT_NAME})
    install(DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/docs/${PROJECT_NAME}
            TYPE DOC
            CONFIGURATIONS Debug)
  endif(BUILD_DOC)
endif(DOXYGEN_FOUND)
