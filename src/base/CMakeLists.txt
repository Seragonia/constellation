add_library(base STATIC crc32c.c error.c siphash.c src_slice.c utf8.c)
target_include_directories(base PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
cn_trap_ubsan(base)
cn_unit_tests(base)
