set(PLAN_SOURCES plan_arena.c plan_node.c)
add_library(plan STATIC ${PLAN_SOURCES})
target_include_directories(plan PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(plan PUBLIC pc)
cn_unit_tests(plan)
if(TARGET unit_plan)
  target_include_directories(unit_plan PRIVATE ${CMAKE_SOURCE_DIR}/tests/unit/buf ${CMAKE_SOURCE_DIR}/src/tmp
                                               ${CMAKE_SOURCE_DIR}/src/buf)
endif()

# Fault tests on the simulated OS: plan built again over pc, tmp, buf, mem and sch.
file(GLOB plan_sim_srcs CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tests/unit/plan_sim/*.c)
if(plan_sim_srcs)
  foreach(m pc tmp buf mem sch)
    get_target_property(${m}_srcs ${m} SOURCES)
    list(TRANSFORM ${m}_srcs PREPEND ${CMAKE_SOURCE_DIR}/src/${m}/)
  endforeach()
  list(TRANSFORM PLAN_SOURCES PREPEND ${CMAKE_CURRENT_SOURCE_DIR}/)
  add_executable(unit_plan_sim ${plan_sim_srcs} ${CMAKE_SOURCE_DIR}/tests/unit/cn_test.c ${PLAN_SOURCES} ${pc_srcs}
                               ${tmp_srcs} ${buf_srcs} ${mem_srcs} ${sch_srcs})
  target_include_directories(unit_plan_sim PRIVATE ${CMAKE_SOURCE_DIR}/tests/unit ${CMAKE_SOURCE_DIR}/tests/unit/buf
                                                   ${CMAKE_SOURCE_DIR}/tests/unit/tmp ${CMAKE_SOURCE_DIR}/tests/unit/plan
                                                   ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/src/pc
                                                   ${CMAKE_SOURCE_DIR}/src/tmp ${CMAKE_SOURCE_DIR}/src/buf
                                                   ${CMAKE_SOURCE_DIR}/src/mem ${CMAKE_SOURCE_DIR}/src/sch)
  target_link_libraries(unit_plan_sim PRIVATE base fmt os_sim)
  target_compile_definitions(unit_plan_sim PRIVATE BUF_TEST_SIM)
  cn_add_test(unit_plan_sim)
endif()
