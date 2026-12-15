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

# ParseAndAddDrogonTests(<target_name>)
#
# Glob the test sources (*.cc/*.cpp/*.cxx) in the current source
# directory -- the same directory whose test_main.<ext> the generated
# test/CMakeLists.txt already builds into <target_name> -- and build
# them (including test_main, which provides main()) into an executable
# named <target_name>_tests linked against Drogon::Drogon, registered
# with CTest. With no test sources present this only warns.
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
