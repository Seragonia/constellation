set(CKPT_SOURCES ckpt_commit.c ckpt_core.c ckpt_recover.c ckpt_root.c ckpt_run.c ckpt_seq.c)
add_library(ckpt STATIC ${CKPT_SOURCES})
target_include_directories(ckpt PUBLIC ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/include)
target_link_libraries(ckpt PUBLIC base os fmt mem sch buf sm bt tmp log txn val store)
cn_trap_ubsan(ckpt DECODER)

# Recovery, root and fault tests: every layer below built again on the simulated OS.
file(GLOB sim_srcs CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tests/unit/ckpt_sim/*.c)
if(sim_srcs)
  set(lower_srcs)
  foreach(m mem sch buf sm tmp bt pc log txn val sort store)
    get_target_property(srcs ${m} SOURCES)
    list(TRANSFORM srcs PREPEND ${CMAKE_SOURCE_DIR}/src/${m}/)
    list(APPEND lower_srcs ${srcs})
  endforeach()
  add_executable(unit_ckpt_sim ${sim_srcs} ${CMAKE_SOURCE_DIR}/tests/unit/cn_test.c ${CKPT_SOURCES} ${lower_srcs})
  target_include_directories(unit_ckpt_sim PRIVATE ${CMAKE_SOURCE_DIR}/tests/unit ${CMAKE_SOURCE_DIR}/tests/unit/buf
                                                   ${CMAKE_SOURCE_DIR}/tests/unit/log
                                                   ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/src/buf
                                                   ${CMAKE_SOURCE_DIR}/src/mem ${CMAKE_SOURCE_DIR}/src/sch
                                                   ${CMAKE_SOURCE_DIR}/src/sm ${CMAKE_SOURCE_DIR}/src/tmp
                                                   ${CMAKE_SOURCE_DIR}/src/bt ${CMAKE_SOURCE_DIR}/src/pc
                                                   ${CMAKE_SOURCE_DIR}/src/log
                                                   ${CMAKE_SOURCE_DIR}/src/txn ${CMAKE_SOURCE_DIR}/src/val
                                                   ${CMAKE_SOURCE_DIR}/src/store ${CMAKE_SOURCE_DIR}/src/sort ${CMAKE_SOURCE_DIR}/include)
  target_link_libraries(unit_ckpt_sim PRIVATE base fmt os_sim)
  target_compile_definitions(unit_ckpt_sim PRIVATE BUF_TEST_SIM LOG_TEST_SIM)
  cn_add_test(unit_ckpt_sim)
endif()
