set(IO_SOURCES io_check.c io_codec.c io_conv_arrow.c io_conv_graphml.c io_conv_jsonld.c io_conv_rdfxml.c io_csv.c io_gzip.c io_hist.c io_json.c io_lz4.c io_pq_decode.c io_pq_meta.c io_pq_nested.c io_read_csv.c io_read_jsonl.c
               io_read_nt.c io_read_ttl.c io_path.c io_pq_variant.c io_read_arrow.c io_read_parquet.c io_reader.c io_seekable.c io_snappy.c io_thrift.c io_write.c io_write_arrow.c io_write_json.c io_write_parquet.c
               io_write_text.c io_xml.c io_zstd.c)
add_library(io STATIC ${IO_SOURCES})
target_include_directories(io PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(io PUBLIC tmp mem exec PRIVATE cn_zlib cn_zstd)
cn_trap_ubsan(io DECODER)
cn_unit_tests(io)
if(TARGET unit_io)
  # About 150 s alone in release; the timeout only catches a hang.
  set_tests_properties(unit_io PROPERTIES TIMEOUT 1500)
  target_include_directories(unit_io PRIVATE ${CMAKE_SOURCE_DIR}/tests/unit/buf ${CMAKE_CURRENT_SOURCE_DIR})
  target_compile_definitions(unit_io PRIVATE IO_TEST_DATA_DIR="${CMAKE_SOURCE_DIR}/tests/unit/io/data")
endif()

# W3C Turtle, TriG, RDF/XML, N-Triples and N-Quads cases, listed at configure time by the harness's own manifest reader.
file(GLOB CN_RDF11_TESTS LIST_DIRECTORIES true ${CMAKE_SOURCE_DIR}/downloads/rdf-tests-c68f2340/rdf-tests-c68f2340*/rdf/rdf11)
if(TARGET unit_io AND CN_RDF11_TESTS)
  find_program(CN_PYTHON NAMES python python3 REQUIRED)
  foreach(suite turtle trig xml n-triples n-quads)
    set(list_${suite} ${CMAKE_CURRENT_BINARY_DIR}/w3c_${suite}.tsv)
    execute_process(COMMAND ${CN_PYTHON} -I ${CMAKE_SOURCE_DIR}/tests/harness/adapters/w3c.py rdf
                            ${CN_RDF11_TESTS}/rdf-${suite}/manifest.ttl ${list_${suite}} COMMAND_ERROR_IS_FATAL ANY OUTPUT_QUIET)
  endforeach()
  target_compile_definitions(unit_io PRIVATE CN_W3C_TURTLE_LIST="${list_turtle}" CN_W3C_TRIG_LIST="${list_trig}"
                                             CN_W3C_RDFXML_LIST="${list_xml}" CN_W3C_NTRIPLES_LIST="${list_n-triples}"
                                             CN_W3C_NQUADS_LIST="${list_n-quads}")
endif()

# z_io_*: each decoder under libFuzzer, run briefly by ctest from its seeds in tests/unit/io/fuzz/seeds/<target without z_io_>.
if(CN_FUZZ)
  # The decoders built again with coverage, the zstd port too, so libFuzzer sees their branches.
  add_library(io_fuzz_zstd OBJECT ${CMAKE_SOURCE_DIR}/src/third_party/zstd/zstd_block.c)
  target_link_libraries(io_fuzz_zstd PRIVATE cn_zstd)
  cn_third_party(io_fuzz_zstd)
  target_compile_options(io_fuzz_zstd PRIVATE -fsanitize=fuzzer-no-link)
  file(GLOB io_fuzz_srcs CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tests/unit/io/fuzz/z_*.c)
  foreach(src IN LISTS io_fuzz_srcs)
    get_filename_component(name ${src} NAME_WE)
    add_executable(${name} ${src} ${CMAKE_SOURCE_DIR}/tests/unit/cn_test_os.c ${IO_SOURCES} $<TARGET_OBJECTS:io_fuzz_zstd>)
    target_include_directories(${name} PRIVATE ${CMAKE_SOURCE_DIR}/tests/unit ${CMAKE_SOURCE_DIR}/tests/unit/buf
                                               ${CMAKE_SOURCE_DIR}/tests/unit/io ${CMAKE_CURRENT_SOURCE_DIR})
    target_include_directories(${name} SYSTEM PRIVATE ${CMAKE_SOURCE_DIR}/src/third_party/zstd)
    target_link_libraries(${name} PRIVATE tmp mem exec cn_zlib)
    target_compile_definitions(${name} PRIVATE IO_TEST_DATA_DIR="${CMAKE_SOURCE_DIR}/tests/unit/io/data")
    target_compile_options(${name} PRIVATE -fsanitize=fuzzer)
    target_link_options(${name} PRIVATE -fsanitize=fuzzer)
    string(REPLACE "z_io_" "" corpus ${name})
    cn_add_test(${name}
             COMMAND ${CMAKE_COMMAND} -DFUZZER=$<TARGET_FILE:${name}> -DSEEDS=${CMAKE_SOURCE_DIR}/tests/unit/io/fuzz/seeds/${corpus}
                     -DWORK=${CMAKE_CURRENT_BINARY_DIR}/corpus_${corpus} -P ${CMAKE_SOURCE_DIR}/tests/unit/fmt/fuzz/run_fuzz.cmake
             WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
  endforeach()
endif()
