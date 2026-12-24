file(GLOB ALG_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/*.c)
add_library(alg STATIC ${ALG_SOURCES})
target_include_directories(alg PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
# store's header only: the run reads the graph through store_iter, which tests replace with a small double.
target_include_directories(alg PUBLIC ${CMAKE_SOURCE_DIR}/src/store ${CMAKE_SOURCE_DIR}/src/bt ${CMAKE_SOURCE_DIR}/src/sm)
target_link_libraries(alg PUBLIC base fmt mem sch buf tmp sort pc val plan exec txn ckpt core_math)
cn_trap_ubsan(alg)
cn_unit_tests(alg)
if(TARGET unit_alg)
  target_include_directories(unit_alg PRIVATE ${CMAKE_SOURCE_DIR}/tests/unit/buf ${CMAKE_SOURCE_DIR}/tests/unit/tmp)
  # The 10^6-leaf hub runs alone: with the rest of unit_alg it would not fit one test timeout.
  add_executable(unit_alg_hub ${CMAKE_SOURCE_DIR}/tests/unit/alg_hub/alg_hub.c
                              ${CMAKE_SOURCE_DIR}/tests/unit/alg/alg_store_double.c ${CN_TEST_MAIN})
  target_include_directories(unit_alg_hub PRIVATE ${CMAKE_SOURCE_DIR}/tests/unit ${CMAKE_SOURCE_DIR}/tests/unit/alg ${CMAKE_SOURCE_DIR}/tests/unit/buf
                                                  ${CMAKE_SOURCE_DIR}/tests/unit/tmp)
  target_link_libraries(unit_alg_hub PRIVATE alg)
  cn_add_test(unit_alg_hub)
  # Over 260 s in release on an idle machine.
  set_tests_properties(unit_alg_hub PROPERTIES TIMEOUT 1500)
endif()
# The operator end to end: exec, the real store and the transaction manager.
if(TARGET txn AND TARGET unit_alg)
  add_executable(unit_alg_store ${CMAKE_SOURCE_DIR}/tests/unit/alg_store/alg_op.c
                                ${CMAKE_SOURCE_DIR}/tests/unit/alg_store/refused.c ${CN_TEST_MAIN})
  target_include_directories(unit_alg_store PRIVATE ${CMAKE_SOURCE_DIR}/tests/unit ${CMAKE_SOURCE_DIR}/tests/unit/buf
                                                   ${CMAKE_SOURCE_DIR}/tests/unit/sm ${CMAKE_SOURCE_DIR}/tests/unit/bt
                                                   ${CMAKE_SOURCE_DIR}/tests/unit/txn ${CMAKE_SOURCE_DIR}/src/buf
                                                   ${CMAKE_SOURCE_DIR}/src/txn)
  target_link_libraries(unit_alg_store PRIVATE alg store txn)
  cn_add_test(unit_alg_store)
endif()
# Jobs on the real checkpoint layer: every layer below built again on the simulated OS, as unit_ckpt_sim does.
if(TARGET ckpt AND TARGET unit_alg)
  set(job_srcs)
  foreach(m mem sch buf sm tmp bt log txn val store ckpt sort pc plan exec alg)
    get_target_property(srcs ${m} SOURCES)
    foreach(src ${srcs})
      if(NOT IS_ABSOLUTE ${src})
        set(src ${CMAKE_SOURCE_DIR}/src/${m}/${src})
      endif()
      list(APPEND job_srcs ${src})
    endforeach()
  endforeach()
  # Built through refused.c, which can refuse a call of a job.
  list(FILTER job_srcs EXCLUDE REGEX "/alg_job\\.c$")
  add_executable(unit_alg_job ${CMAKE_SOURCE_DIR}/tests/unit/alg_job/job.c
                              ${CMAKE_SOURCE_DIR}/tests/unit/alg_job/refused.c ${CN_TEST_MAIN} ${job_srcs})
  target_include_directories(unit_alg_job PRIVATE ${CMAKE_SOURCE_DIR}/tests/unit ${CMAKE_SOURCE_DIR}/tests/unit/buf
                                                 ${CMAKE_SOURCE_DIR}/tests/unit/log ${CMAKE_SOURCE_DIR}/tests/unit/ckpt_sim)
  foreach(m mem sch buf sm tmp bt log txn val store ckpt sort pc plan exec alg)
    target_include_directories(unit_alg_job PRIVATE ${CMAKE_SOURCE_DIR}/src/${m})
  endforeach()
  target_include_directories(unit_alg_job PRIVATE ${CMAKE_SOURCE_DIR}/include)
  target_link_libraries(unit_alg_job PRIVATE base fmt os_sim core_math)
  target_compile_definitions(unit_alg_job PRIVATE BUF_TEST_SIM LOG_TEST_SIM)
  cn_add_test(unit_alg_job)
endif()
