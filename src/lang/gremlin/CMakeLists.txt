add_library(lang_gremlin STATIC frontend.c names.c gremlin_grammar.c parse.c bind.c lower.c lower_value.c lower_step.c)
target_include_directories(lang_gremlin PUBLIC ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/src/exec)
target_link_libraries(lang_gremlin PUBLIC lang store txn val)
cn_trap_ubsan(lang_gremlin DECODER)
cn_unit_tests(lang_gremlin)
if(TARGET unit_lang_gremlin)
  target_include_directories(unit_lang_gremlin PRIVATE ${CMAKE_SOURCE_DIR}/tests/unit/plan ${CMAKE_SOURCE_DIR}/tests/unit/buf
                                                       ${CMAKE_SOURCE_DIR}/src/plan ${CMAKE_SOURCE_DIR}/src/tmp
                                                       ${CMAKE_SOURCE_DIR}/src/buf)
endif()
