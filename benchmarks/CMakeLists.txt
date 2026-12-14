add_executable(drogon_bench drogon_bench.cc)
target_link_libraries(drogon_bench PRIVATE Drogon::Drogon)
set_property(TARGET drogon_bench PROPERTY CXX_STANDARD ${DROGON_CXX_STANDARD})
set_property(TARGET drogon_bench PROPERTY CXX_STANDARD_REQUIRED ON)
set_property(TARGET drogon_bench PROPERTY CXX_EXTENSIONS OFF)
if(NOT ${CMAKE_PLATFORM_NAME} STREQUAL "Windows" AND
   CMAKE_CXX_COMPILER_ID MATCHES GNU|Clang)
    target_compile_options(drogon_bench PRIVATE -Wall -Wextra -Werror)
endif()
