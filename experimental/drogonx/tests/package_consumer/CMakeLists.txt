cmake_minimum_required(VERSION 3.20)
project(drogonx_package_consumer LANGUAGES CXX)

find_package(DrogonX CONFIG REQUIRED)

add_executable(drogonx_package_consumer main.cpp)
target_link_libraries(drogonx_package_consumer PRIVATE DrogonX::Framework)
