# The zstd educational decoder's block decoding, changed to stream (zstd_block.c names the changes).
add_library(cn_zstd STATIC zstd_block.c)
target_include_directories(cn_zstd SYSTEM PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
cn_third_party(cn_zstd)
