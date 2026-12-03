add_library(core_math STATIC cr_log.c)
target_include_directories(core_math PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
cn_third_party(core_math)
