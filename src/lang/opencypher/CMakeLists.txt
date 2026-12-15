add_library(lang_opencypher STATIC cy_names.c cy_parse.c cy_frontend.c cy_bind.c cy_expr.c cy_scope.c cy_query.c
                                   cy_clause.c cy_match.c cy_update.c cy_gql.c)
target_include_directories(lang_opencypher PUBLIC ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/src/exec
                                                  ${CMAKE_SOURCE_DIR}/src/store ${CMAKE_SOURCE_DIR}/src/txn)
target_link_libraries(lang_opencypher PUBLIC lang val exec store)
cn_trap_ubsan(lang_opencypher DECODER)
cn_unit_tests(lang_opencypher)
if(TARGET unit_lang_opencypher)
  target_include_directories(unit_lang_opencypher PRIVATE ${CMAKE_SOURCE_DIR}/tests/unit/plan
                                                         ${CMAKE_SOURCE_DIR}/tests/unit/buf ${CMAKE_SOURCE_DIR}/src/plan
                                                         ${CMAKE_SOURCE_DIR}/src/tmp ${CMAKE_SOURCE_DIR}/src/buf)
  # Every statement of the TCK with what the parser must do, written by the TCK adapter at configure time.
  set(corpus ${CMAKE_CURRENT_BINARY_DIR}/tck_corpus.tsv)
  execute_process(COMMAND ${CN_PYTHON} -I ${CMAKE_SOURCE_DIR}/tests/harness/adapters/tck.py --corpus ${corpus}
                  COMMAND_ERROR_IS_FATAL ANY)
  target_compile_definitions(unit_lang_opencypher PRIVATE CN_TCK_CORPUS="${corpus}")
endif()
