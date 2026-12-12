cmake_minimum_required(VERSION 3.16)
project(drogon_bench LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()
find_package(Drogon REQUIRED CONFIG)
find_package(Threads REQUIRED)

add_executable(drogon_bench main.cc)
target_link_libraries(drogon_bench PRIVATE Drogon::Drogon Threads::Threads)
