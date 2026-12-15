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

    include(FindPackageHandleStandardArgs)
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
endif(Hiredis_FOUND)

if(Hiredis_FOUND AND WIN32 AND MINGW)
        target_link_libraries(Hiredis_lib INTERFACE ws2_32 secur32 crypt32 bcrypt zstd curl shlwapi)
endif()