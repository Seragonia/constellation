set(PC_SOURCES pc_array.c pc_pq.c)
add_library(pc STATIC ${PC_SOURCES})
target_include_directories(pc PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(pc PUBLIC tmp)
cn_trap_ubsan(pc)
cn_unit_tests(pc)
if(TARGET unit_pc)
  target_include_directories(unit_pc PRIVATE ${CMAKE_SOURCE_DIR}/tests/unit/buf)
endif()

# Fault tests on the simulated OS: pc built again over tmp, buf, mem and sch.
file(GLOB pc_sim_srcs CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tests/unit/pc_sim/*.c)
if(pc_sim_srcs)
  foreach(m tmp buf mem sch)
    get_target_property(${m}_srcs ${m} SOURCES)
    list(TRANSFORM ${m}_srcs PREPEND ${CMAKE_SOURCE_DIR}/src/${m}/)
  endforeach()
  list(TRANSFORM PC_SOURCES PREPEND ${CMAKE_CURRENT_SOURCE_DIR}/)
  add_executable(unit_pc_sim ${pc_sim_srcs} ${CMAKE_SOURCE_DIR}/tests/unit/cn_test.c ${PC_SOURCES} ${tmp_srcs}
                             ${buf_srcs} ${mem_srcs} ${sch_srcs})
  target_include_directories(unit_pc_sim PRIVATE ${CMAKE_SOURCE_DIR}/tests/unit ${CMAKE_SOURCE_DIR}/tests/unit/buf
                                                 ${CMAKE_SOURCE_DIR}/tests/unit/tmp ${CMAKE_SOURCE_DIR}/tests/unit/pc
                                                 ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/src/tmp
                                                 ${CMAKE_SOURCE_DIR}/src/buf ${CMAKE_SOURCE_DIR}/src/mem
                                                 ${CMAKE_SOURCE_DIR}/src/sch)
  target_link_libraries(unit_pc_sim PRIVATE base fmt os_sim)
  target_compile_definitions(unit_pc_sim PRIVATE BUF_TEST_SIM)
  cn_add_test(unit_pc_sim)
endif()
if(TARGET unit_pc)
  target_include_directories(unit_pc PRIVATE ${CMAKE_SOURCE_DIR}/tests/unit/sort)
  target_link_libraries(unit_pc PRIVATE sort)
  cn_add_test(unit_pc_concurrent COMMAND unit_pc u_sort_pc_concurrent)
endif()
