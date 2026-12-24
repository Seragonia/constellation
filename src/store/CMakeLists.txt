set(STORE_SOURCES store.c store_write.c store_intern.c store_index.c store_name.c store_term.c store_key.c store_merge.c store_claim.c
                  store_cat.c store_build.c store_rebuild.c store_drain.c store_check.c store_check_pages.c)
add_library(store STATIC ${STORE_SOURCES})
target_include_directories(store PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(store PUBLIC base os fmt mem sch buf sm bt tmp sort val)
# Until txn's code lands the header is all store needs; its tests link a double of the calls they reach.
if(TARGET txn)
  target_link_libraries(store PUBLIC txn)
else()
  target_include_directories(store PUBLIC ${CMAKE_SOURCE_DIR}/src/txn)
endif()
cn_trap_ubsan(store)
cn_unit_tests(store)
if(TARGET unit_store)
  target_include_directories(unit_store PRIVATE ${CMAKE_SOURCE_DIR}/tests/unit/buf ${CMAKE_SOURCE_DIR}/tests/unit/sm
                                                ${CMAKE_SOURCE_DIR}/tests/unit/bt ${CMAKE_SOURCE_DIR}/src/buf
                                                ${CMAKE_SOURCE_DIR}/tests/unit/txn ${CMAKE_SOURCE_DIR}/src/txn)
  # The suite syncs its files thousands of times, which takes most of an hour on a virtual disk.
  set_tests_properties(unit_store PROPERTIES TIMEOUT 7200)
  # The threaded test alone, for ctest --repeat.
  cn_add_test(unit_store_claim_race COMMAND unit_store u_store_claim_race)
  cn_add_test(unit_store_intern_tickets COMMAND unit_store u_store_intern_tickets)
  cn_add_test(unit_store_intern_race COMMAND unit_store u_store_intern_race)
endif()
