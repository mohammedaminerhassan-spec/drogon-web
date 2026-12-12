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
include(FindPackageHandleStandardArgs)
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
