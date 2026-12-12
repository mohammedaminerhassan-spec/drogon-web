include(FindPackageHandleStandardArgs)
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
endif(Brotli_FOUND)
