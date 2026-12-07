# The JNI library and one jar that carries it per platform with its SHA-256.
add_library(constellation_jni SHARED cn_jni.c)
target_include_directories(constellation_jni SYSTEM PRIVATE ${JNI_INCLUDE_DIRS})
target_include_directories(constellation_jni PRIVATE ${CN_BIND_COMMON} ${CMAKE_SOURCE_DIR}/include)
target_link_libraries(constellation_jni PRIVATE ${CN_ENGINE})

file(GLOB CN_JAVA_SRCS CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/src/io/constellation/*.java)
set(CN_JAVA_CLASSES ${CMAKE_CURRENT_BINARY_DIR}/classes)
set(CN_JAVA_STAGE ${CMAKE_CURRENT_BINARY_DIR}/stage)
set(CN_JAR ${CMAKE_CURRENT_BINARY_DIR}/constellation.jar)
add_custom_command(
  OUTPUT ${CN_JAR}
  COMMAND ${CMAKE_COMMAND} -E rm -rf ${CN_JAVA_CLASSES} ${CN_JAVA_STAGE}
  COMMAND ${Java_JAVAC_EXECUTABLE} --release 11 -Xlint:all -Werror -encoding UTF-8 -d ${CN_JAVA_CLASSES} ${CN_JAVA_SRCS}
  COMMAND ${CMAKE_COMMAND} -DLIB=$<TARGET_FILE:constellation_jni>
          -DDEST=${CN_JAVA_STAGE}/io/constellation/native/${CN_PLATFORM} -P ${CMAKE_CURRENT_SOURCE_DIR}/stage.cmake
  COMMAND ${Java_JAR_EXECUTABLE} --create --file ${CN_JAR} -C ${CN_JAVA_CLASSES} . -C ${CN_JAVA_STAGE} .
  DEPENDS ${CN_JAVA_SRCS} constellation_jni ${CMAKE_CURRENT_SOURCE_DIR}/stage.cmake
  VERBATIM)
add_custom_target(constellation_jar ALL DEPENDS ${CN_JAR})

# Tests: one plain main per *Test class, on JDK 19 and, for u_java_min_version, on the JDK 11 and 17 runtimes.
file(GLOB CN_JAVA_TESTS CONFIGURE_DEPENDS ${CN_BIND_TESTS}/java/*.java)
set(CN_JAVA_TEST_CLASSES ${CMAKE_CURRENT_BINARY_DIR}/test-classes)
if(NOT CN_JAVA_TESTS)
  return()
endif()
add_custom_command(
  OUTPUT ${CN_JAVA_TEST_CLASSES}/.built
  COMMAND ${Java_JAVAC_EXECUTABLE} --release 11 -Xlint:all -Werror -encoding UTF-8 -cp ${CN_JAR}
          -d ${CN_JAVA_TEST_CLASSES} ${CN_JAVA_TESTS}
  COMMAND ${CMAKE_COMMAND} -E touch ${CN_JAVA_TEST_CLASSES}/.built
  DEPENDS ${CN_JAVA_TESTS} ${CN_JAR}
  VERBATIM)
add_custom_target(constellation_java_tests ALL DEPENDS ${CN_JAVA_TEST_CLASSES}/.built)

# Another JNI library with clashing symbol names, for u_java_other_native.
add_library(other_native SHARED ${CN_BIND_TESTS}/java/other_native.c)
target_include_directories(other_native SYSTEM PRIVATE ${JNI_INCLUDE_DIRS})

set(CN_JDKS 19 ${Java_JAVA_EXECUTABLE})
foreach(v 11 17)
  file(GLOB java_exe ${CMAKE_SOURCE_DIR}/downloads/OpenJDK${v}U-*/*/bin/java${CMAKE_EXECUTABLE_SUFFIX})
  if(java_exe)
    list(APPEND CN_JDKS ${v} ${java_exe})
  endif()
endforeach()
set(CN_JAVA_CP "${CN_JAR}$<SEMICOLON>${CN_JAVA_TEST_CLASSES}")
if(NOT WIN32)
  set(CN_JAVA_CP "${CN_JAR}:${CN_JAVA_TEST_CLASSES}")
endif()
foreach(t IN LISTS CN_JAVA_TESTS)
  get_filename_component(name ${t} NAME_WE)
  if(NOT name MATCHES "Test$")
    continue()
  endif()
  set(jdks ${CN_JDKS})
  while(jdks)
    list(POP_FRONT jdks v exe)
    cn_add_test(java_${name}_${v} COMMAND ${exe} -Xcheck:jni -cp ${CN_JAVA_CP}
                -Dconstellation.library.path=$<TARGET_FILE:constellation_jni>
                -Dconstellation.cache.dir=${CMAKE_CURRENT_BINARY_DIR}/cache
                -Dconstellation.jar=${CN_JAR} -Dother.native=$<TARGET_FILE:other_native>
                -Dconstellation.tests=${CN_BIND_TESTS} ${name})
    # -Xcheck:jni only warns; a warning is a binding bug.
    set_tests_properties(java_${name}_${v} PROPERTIES FAIL_REGULAR_EXPRESSION "WARNING in native method|FATAL ERROR")
  endwhile()
endforeach()
