# Each port keeps its own CMakeLists.txt in its directory.
file(GLOB CN_THIRD_PARTY_PORTS LIST_DIRECTORIES true ${CMAKE_CURRENT_SOURCE_DIR}/*)
foreach(port IN LISTS CN_THIRD_PARTY_PORTS)
  if(EXISTS ${port}/CMakeLists.txt)
    add_subdirectory(${port})
  endif()
endforeach()
