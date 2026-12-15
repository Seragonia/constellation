set(SM_SOURCES sm.c sm_check.c)
add_library(sm STATIC ${SM_SOURCES})
target_include_directories(sm PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(sm PUBLIC base os fmt mem sch buf)
cn_trap_ubsan(sm DECODER)
cn_unit_tests(sm)
if(TARGET unit_sm)
  target_include_directories(unit_sm PRIVATE ${CMAKE_SOURCE_DIR}/tests/unit/buf ${CMAKE_SOURCE_DIR}/src/buf)
  # The threaded test alone, for ctest --repeat.
  cn_add_test(unit_sm_latch_order COMMAND unit_sm u_sm_latch_order)
endif()

# Growth limits, refused resizes and large sparse maps: mem, sch, buf and sm built again on the simulated OS.
file(GLOB sim_srcs CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tests/unit/sm_sim/*.c)
if(sim_srcs)
  get_target_property(mem_srcs mem SOURCES)
  get_target_property(sch_srcs sch SOURCES)
  get_target_property(buf_srcs buf SOURCES)
  list(TRANSFORM mem_srcs PREPEND ${CMAKE_SOURCE_DIR}/src/mem/)
  list(TRANSFORM sch_srcs PREPEND ${CMAKE_SOURCE_DIR}/src/sch/)
  list(TRANSFORM buf_srcs PREPEND ${CMAKE_SOURCE_DIR}/src/buf/)
  add_executable(unit_sm_sim ${sim_srcs} ${CMAKE_SOURCE_DIR}/tests/unit/cn_test.c ${SM_SOURCES} ${buf_srcs}
                             ${mem_srcs} ${sch_srcs})
  target_include_directories(unit_sm_sim PRIVATE ${CMAKE_SOURCE_DIR}/tests/unit ${CMAKE_SOURCE_DIR}/tests/unit/buf
                                                 ${CMAKE_SOURCE_DIR}/tests/unit/sm ${CMAKE_CURRENT_SOURCE_DIR}
                                                 ${CMAKE_SOURCE_DIR}/src/buf ${CMAKE_SOURCE_DIR}/src/mem
                                                 ${CMAKE_SOURCE_DIR}/src/sch)
  target_link_libraries(unit_sm_sim PRIVATE base fmt os_sim)
  target_compile_definitions(unit_sm_sim PRIVATE BUF_TEST_SIM)
  cn_add_test(unit_sm_sim)
endif()
