set(SORT_SOURCES sort.c sort_run.c sort_merge.c sort_park.c)
add_library(sort STATIC ${SORT_SOURCES})
target_include_directories(sort PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(sort PUBLIC tmp)
cn_trap_ubsan(sort)
cn_unit_tests(sort)
if(TARGET unit_sort)
  target_include_directories(unit_sort PRIVATE ${CMAKE_SOURCE_DIR}/tests/unit/buf)
endif()

# Fault tests on the simulated OS: the sorter built again over tmp, buf, mem and sch.
file(GLOB sort_sim_srcs CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tests/unit/sort_sim/*.c)
if(sort_sim_srcs)
  foreach(m tmp buf mem sch)
    get_target_property(${m}_srcs ${m} SOURCES)
    list(TRANSFORM ${m}_srcs PREPEND ${CMAKE_SOURCE_DIR}/src/${m}/)
  endforeach()
  list(TRANSFORM SORT_SOURCES PREPEND ${CMAKE_CURRENT_SOURCE_DIR}/)
  add_executable(unit_sort_sim ${sort_sim_srcs} ${CMAKE_SOURCE_DIR}/tests/unit/cn_test.c ${SORT_SOURCES} ${tmp_srcs}
                               ${buf_srcs} ${mem_srcs} ${sch_srcs})
  target_include_directories(unit_sort_sim PRIVATE ${CMAKE_SOURCE_DIR}/tests/unit ${CMAKE_SOURCE_DIR}/tests/unit/buf ${CMAKE_SOURCE_DIR}/tests/unit/sort
                                                   ${CMAKE_SOURCE_DIR}/tests/unit/tmp ${CMAKE_CURRENT_SOURCE_DIR}
                                                   ${CMAKE_SOURCE_DIR}/src/tmp ${CMAKE_SOURCE_DIR}/src/buf
                                                   ${CMAKE_SOURCE_DIR}/src/mem ${CMAKE_SOURCE_DIR}/src/sch)
  target_link_libraries(unit_sort_sim PRIVATE base fmt os_sim)
  target_compile_definitions(unit_sort_sim PRIVATE BUF_TEST_SIM)
  cn_add_test(unit_sort_sim)
endif()
