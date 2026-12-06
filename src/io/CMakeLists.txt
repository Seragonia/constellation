set(IO_SOURCES io_check.c io_codec.c io_csv.c io_gzip.c io_hist.c io_lz4.c io_pq_decode.c io_pq_meta.c io_pq_nested.c io_read_csv.c
               io_read_nt.c io_path.c io_pq_variant.c io_read_parquet.c io_reader.c io_seekable.c io_snappy.c io_split.c io_thrift.c io_zstd.c)
add_library(io STATIC ${IO_SOURCES})
target_include_directories(io PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(io PUBLIC tmp mem exec PRIVATE cn_zlib cn_zstd)
cn_trap_ubsan(io)
cn_unit_tests(io)
if(TARGET unit_io)
  target_include_directories(unit_io PRIVATE ${CMAKE_SOURCE_DIR}/tests/unit/buf ${CMAKE_CURRENT_SOURCE_DIR})
  target_compile_definitions(unit_io PRIVATE IO_TEST_DATA_DIR="${CMAKE_SOURCE_DIR}/tests/unit/io/data")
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
    add_executable(${name} ${src} ${IO_SOURCES} $<TARGET_OBJECTS:io_fuzz_zstd>)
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
