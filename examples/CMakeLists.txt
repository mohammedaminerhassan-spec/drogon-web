add_executable(crud_smoke crud_smoke/main.cc)
target_link_libraries(crud_smoke PRIVATE Drogon::Drogon)
set_property(TARGET crud_smoke PROPERTY CXX_STANDARD ${DROGON_CXX_STANDARD})
set_property(TARGET crud_smoke PROPERTY CXX_STANDARD_REQUIRED ON)
set_property(TARGET crud_smoke PROPERTY CXX_EXTENSIONS OFF)
if(NOT ${CMAKE_PLATFORM_NAME} STREQUAL "Windows" AND
   CMAKE_CXX_COMPILER_ID MATCHES GNU|Clang)
    target_compile_options(crud_smoke PRIVATE -Wall -Wextra -Werror)
endif()
