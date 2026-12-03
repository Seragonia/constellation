# zlib 1.4's inflate and deflate, verbatim, without its own allocator (Z_SOLO), with const input (ZLIB_CONST).
add_library(cn_zlib STATIC adler32.c crc32.c deflate.c inffast.c inflate.c inftrees.c trees.c zutil.c)
target_include_directories(cn_zlib SYSTEM PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(cn_zlib PUBLIC Z_SOLO ZLIB_CONST)
cn_third_party(cn_zlib)
