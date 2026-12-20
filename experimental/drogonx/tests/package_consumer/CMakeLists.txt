cmake_minimum_required(VERSION 3.20)
project(drogonx_package_consumer LANGUAGES CXX)

find_package(DrogonX 0.2 CONFIG REQUIRED)

add_executable(drogonx_package_consumer main.cpp)
target_compile_features(drogonx_package_consumer PRIVATE cxx_std_20)
target_link_libraries(drogonx_package_consumer PRIVATE
    DrogonX::Runtime
    DrogonX::HTTP
    DrogonX::Server
    DrogonX::Client
    DrogonX::TLS
    DrogonX::WebSocket
    DrogonX::DB
    DrogonX::SQLite
    DrogonX::Postgres
    DrogonX::Json)
# DrogonX::IoUring is only created/exported on Linux installs.
if(TARGET DrogonX::IoUring)
    target_link_libraries(drogonx_package_consumer PRIVATE DrogonX::IoUring)
endif()
