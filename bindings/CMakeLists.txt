# Java and Python bindings. Each native library links the engine statically. The binding tests also run each suite
# against the test stub, whose markers reach paths the engine cannot (a lost commit outcome, a slow commit), through
# separately named libraries in test-only directories that no package takes.
set(CN_BIND_COMMON ${CMAKE_CURRENT_SOURCE_DIR}/common)
add_library(cn_stub STATIC ${CMAKE_SOURCE_DIR}/tests/bindings/stub/cn_stub.c)
target_include_directories(cn_stub PUBLIC ${CMAKE_SOURCE_DIR}/include ${CN_BIND_COMMON})
if(CMAKE_SYSTEM_PROCESSOR MATCHES "AMD64|x86_64")
  set(CN_ARCH x64)
else()
  set(CN_ARCH arm64)
endif()
if(WIN32)
  set(CN_PLATFORM windows-${CN_ARCH})
elseif(APPLE)
  set(CN_PLATFORM macos-${CN_ARCH})
else()
  set(CN_PLATFORM linux-${CN_ARCH})
endif()
set(CN_BIND_TESTS ${CMAKE_SOURCE_DIR}/tests/bindings)
# Python 3.11 exactly: the abi3 extension is built against 3.11 headers, because the 3.11 runtime refuses '#' formats
# compiled with 3.13 headers ("PY_SSIZE_T_CLEAN macro must be defined").
find_package(Python 3.11 EXACT COMPONENTS Interpreter)
if(Python_Interpreter_FOUND)
  cn_add_test(bindings_api_surface COMMAND ${Python_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/check_api.py)
endif()

# On Windows, java.exe and python.exe load the sanitizer runtime too late: it then meets memory it did not allocate.
if(WIN32 AND CN_SANITIZE)
  return()
endif()

find_package(Java 11 COMPONENTS Development)
find_package(JNI COMPONENTS JVM)
if(Java_FOUND AND JNI_FOUND)
  add_subdirectory(java)
endif()

find_package(Python 3.11 EXACT COMPONENTS Interpreter Development.SABIModule)
if(Python_Development.SABIModule_FOUND)
  add_subdirectory(python)
endif()
