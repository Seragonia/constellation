set(TMP_SOURCES tmp_index.c tmp_space.c tmp_stream.c)
add_library(tmp STATIC ${TMP_SOURCES})
target_include_directories(tmp PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(tmp PUBLIC base os fmt mem sch buf)
cn_trap_ubsan(tmp)
cn_unit_tests(tmp)
if(TARGET unit_tmp)
  target_include_directories(unit_tmp PRIVATE ${CMAKE_SOURCE_DIR}/tests/unit/buf)
  # The threaded test alone, for ctest --repeat.
  cn_add_test(unit_tmp_concurrent COMMAND unit_tmp u_tmp_concurrent)
endif()

# Fault, crash and schedule tests: mem, sch, buf and tmp built again on the simulated OS.
file(GLOB sim_srcs CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tests/unit/tmp_sim/*.c)
if(sim_srcs)
  get_target_property(mem_srcs mem SOURCES)
  get_target_property(sch_srcs sch SOURCES)
  get_target_property(buf_srcs buf SOURCES)
  list(TRANSFORM mem_srcs PREPEND ${CMAKE_SOURCE_DIR}/src/mem/)
  list(TRANSFORM sch_srcs PREPEND ${CMAKE_SOURCE_DIR}/src/sch/)
  list(TRANSFORM buf_srcs PREPEND ${CMAKE_SOURCE_DIR}/src/buf/)
  add_executable(unit_tmp_sim ${sim_srcs} ${CMAKE_SOURCE_DIR}/tests/unit/cn_test.c ${TMP_SOURCES} ${buf_srcs}
                              ${mem_srcs} ${sch_srcs})
  target_include_directories(unit_tmp_sim PRIVATE ${CMAKE_SOURCE_DIR}/tests/unit ${CMAKE_SOURCE_DIR}/tests/unit/buf
                                                  ${CMAKE_SOURCE_DIR}/tests/unit/tmp ${CMAKE_CURRENT_SOURCE_DIR}
                                                  ${CMAKE_SOURCE_DIR}/src/buf ${CMAKE_SOURCE_DIR}/src/mem
                                                  ${CMAKE_SOURCE_DIR}/src/sch)
  target_link_libraries(unit_tmp_sim PRIVATE base fmt os_sim)
  target_compile_definitions(unit_tmp_sim PRIVATE BUF_TEST_SIM)
  cn_add_test(unit_tmp_sim)
endif()
