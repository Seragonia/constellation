# The only file that sets compiler and linker flags.
# CMake's own per-configuration defaults are cleared so this file is the only source of flags.
foreach(c DEBUG RELEASE RELWITHDEBINFO MINSIZEREL)
  set(CMAKE_C_FLAGS_${c} "" CACHE STRING "" FORCE)
endforeach()
set(CN_WARN -std=c23 -Wall -Wextra -Wpedantic -Werror -Wconversion -Wsign-conversion -Wshadow
    -Wstrict-prototypes -Wmissing-prototypes -Wvla -Wframe-larger-than=4096
    -fno-strict-aliasing -fno-common -fvisibility=hidden -fstack-usage)
# x86-64-v2 (SSE4.2, POPCNT) is required by every supported x64 Windows and Linux CPU since 2009; it gives CRC32C in one
# instruction per 8 bytes. ARM64 builds use the CRC extension of ARMv8.1.
if(CMAKE_SYSTEM_PROCESSOR MATCHES "AMD64|x86_64")
  list(APPEND CN_WARN -march=x86-64-v2)
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "ARM64|aarch64")
  list(APPEND CN_WARN -march=armv8.1-a+crc)
endif()
set(CN_TRAP_UBSAN -fsanitize=signed-integer-overflow,bounds,shift -fsanitize-trap)

if(WIN32)
  # Clang targets the MSVC runtime; the C runtime warnings are about MSVC's own "secure" variants.
  list(APPEND CN_WARN -D_CRT_SECURE_NO_WARNINGS)
  set(CN_LINK -fuse-ld=lld)
  # The static runtime, so a binding module needs no DLL beyond Windows and its host; ASan supports only the DLL one.
  if(NOT CN_SANITIZE STREQUAL "asan")
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
  endif()
else()
  # -std=c23 hides POSIX on glibc; this shows it with the GNU additions (getdents64, renameat2, statx, O_PATH).
  # macOS shows its extensions by default.
  list(APPEND CN_WARN -D_GNU_SOURCE)
  # The adapters' shared library links the static libraries, so every object is position independent.
  set(CMAKE_POSITION_INDEPENDENT_CODE ON)
  # The C math functions live in libm, last on every link line so static libraries find them.
  set(CMAKE_C_STANDARD_LIBRARIES "-lm")
  set(CN_LINK "")
endif()

if(CN_SANITIZE STREQUAL "asan")
  set(CN_MODE_C -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=all)
  set(CN_MODE_L -fsanitize=address,undefined)
elseif(CMAKE_BUILD_TYPE STREQUAL "Release")
  set(CN_MODE_C -O2 -fstack-protector-strong -ftrivial-auto-var-init=zero)
  if(WIN32)
    list(APPEND CN_MODE_C -Xclang -cfguard)
    set(CN_MODE_L -Wl,/guard:cf)
  else()
    list(APPEND CN_MODE_C -D_FORTIFY_SOURCE=2)
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
      list(APPEND CN_MODE_C -fcf-protection=full)
    elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64|ARM64")
      list(APPEND CN_MODE_C -mbranch-protection=standard)
    endif()
    # Mach-O binds at load and maps no executable stack by default; its linker has no -z options.
    if(NOT APPLE)
      set(CN_MODE_L -Wl,-z,relro,-z,now,-z,noexecstack)
    endif()
  endif()
  # -DCN_PROFILE=ON: the release code with frame pointers and symbols, for a sampling profiler.
  if(CN_PROFILE)
    list(APPEND CN_MODE_C -g -fno-omit-frame-pointer)
    list(APPEND CN_MODE_L -g)
  endif()
else()
  set(CN_MODE_C -O0 -g)
  set(CN_MODE_L "")
endif()

add_compile_options(${CN_WARN} ${CN_MODE_C})
add_link_options(${CN_LINK} ${CN_MODE_L})

# Trap-mode UBSan stays on in these modules in every build. DECODER adds the check of pointer arithmetic, for a module
# that reads the bytes of a file, a statement or a host; in the others it costs up to a fifth of a query's time.
function(cn_trap_ubsan target)
  if(NOT CN_SANITIZE STREQUAL "asan")
    target_compile_options(${target} PRIVATE ${CN_TRAP_UBSAN})
    if("DECODER" IN_LIST ARGN)
      target_compile_options(${target} PRIVATE -fsanitize=pointer-overflow)
    endif()
  endif()
endfunction()

# Ported third-party code stays verbatim, so its own integer style is not held to our warning set.
function(cn_third_party target)
  target_compile_options(${target} PRIVATE -w)
endfunction()
