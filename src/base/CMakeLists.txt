add_library(base STATIC crc32c.c error.c events.c iri.c siphash.c src_slice.c ucd.c utf8.c)
target_include_directories(base PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
cn_trap_ubsan(base DECODER)
cn_unit_tests(base)
# The checked-in Unicode tables are exactly what the generator writes from the pinned UCD files.
find_program(CN_PYTHON NAMES python python3 REQUIRED)
cn_add_test(x_base_ucd_regen COMMAND ${CN_PYTHON} -I ${CMAKE_SOURCE_DIR}/tools/ucd_gen.py --check)
