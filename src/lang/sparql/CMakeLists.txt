add_library(lang_sparql STATIC scan.c parse.c check.c symbols.c term.c text.c expr.c pattern.c query.c frontend.c grammar.c)
target_include_directories(lang_sparql PUBLIC ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/src/exec
                                              ${CMAKE_SOURCE_DIR}/src/store ${CMAKE_SOURCE_DIR}/src/txn)
target_link_libraries(lang_sparql PUBLIC lang val exec)
cn_trap_ubsan(lang_sparql DECODER)
cn_unit_tests(lang_sparql)
cn_add_test(x_sparql_grammar_regen COMMAND ${CN_PYTHON} -I ${CMAKE_CURRENT_SOURCE_DIR}/grammar.py --check)
if(TARGET unit_lang_sparql)
  target_include_directories(unit_lang_sparql PRIVATE ${CMAKE_SOURCE_DIR}/tests/unit/plan ${CMAKE_SOURCE_DIR}/tests/unit/buf
                                                     ${CMAKE_SOURCE_DIR}/src/plan ${CMAKE_SOURCE_DIR}/src/tmp
                                                     ${CMAKE_SOURCE_DIR}/src/buf)
  target_link_libraries(unit_lang_sparql PRIVATE exec)
endif()

# W3C syntax cases, listed at configure time by the harness's own manifest reader.
file(GLOB CN_RDF_TESTS LIST_DIRECTORIES true ${CMAKE_SOURCE_DIR}/downloads/rdf-tests-c68f2340/rdf-tests-c68f2340*/sparql)
list(FILTER CN_RDF_TESTS EXCLUDE REGEX "\.zip$")
list(TRANSFORM CN_RDF_TESTS REPLACE "/sparql$" "")
if(TARGET unit_lang_sparql AND CN_RDF_TESTS)
  set(list ${CMAKE_CURRENT_BINARY_DIR}/w3c_syntax.tsv)
  execute_process(COMMAND ${CN_PYTHON} -I ${CMAKE_SOURCE_DIR}/tests/harness/adapters/w3c.py syntax ${CN_RDF_TESTS} ${list}
                  COMMAND_ERROR_IS_FATAL ANY OUTPUT_QUIET)
  set(evaluation ${CMAKE_CURRENT_BINARY_DIR}/w3c_evaluation.tsv)
  execute_process(COMMAND ${CN_PYTHON} -I ${CMAKE_SOURCE_DIR}/tests/harness/adapters/w3c.py evaluation ${CN_RDF_TESTS}
                          ${evaluation} COMMAND_ERROR_IS_FATAL ANY OUTPUT_QUIET)
  target_compile_definitions(unit_lang_sparql PRIVATE CN_W3C_SYNTAX_LIST="${list}"
                                                      CN_W3C_EVALUATION_LIST="${evaluation}")
endif()
