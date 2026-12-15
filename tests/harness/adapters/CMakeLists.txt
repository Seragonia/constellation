# Conformance adapters: self-tests always; the TCK suite (one ctest per feature file) with -DCN_TCK=ON, run as
# ctest -L tck once the C API library exists.
find_package(Python3 3.11 REQUIRED COMPONENTS Interpreter)
set(CN_ADAPTERS ${CMAKE_CURRENT_SOURCE_DIR})

cn_add_test(x_cypher_harness_selftest COMMAND ${Python3_EXECUTABLE} -m unittest test_tck WORKING_DIRECTORY ${CN_ADAPTERS})
cn_add_test(x_harness_counts COMMAND ${Python3_EXECUTABLE} -I ${CN_ADAPTERS}/tck.py --count)

cn_add_test(x_harness_gremlin_values COMMAND ${Python3_EXECUTABLE} -I ${CN_ADAPTERS}/test_gremlin.py)

# x_harness_no_popup: broken_dep imports from broken_missing, whose DLL is deleted right after it links; the import
# library stays for broken_dep's link.
add_library(broken_missing SHARED broken/broken_missing.c)
add_library(broken_dep SHARED broken/broken_dep.c)
target_link_libraries(broken_dep PRIVATE broken_missing)
add_custom_command(TARGET broken_missing POST_BUILD COMMAND ${CMAKE_COMMAND} -E rm -f $<TARGET_FILE:broken_missing>)
add_library(broken_trap SHARED broken/broken_trap.c)
cn_add_test(x_harness_no_popup
  COMMAND ${Python3_EXECUTABLE} test_no_popup.py $<TARGET_FILE:broken_dep> $<TARGET_FILE:broken_trap>
  WORKING_DIRECTORY ${CN_ADAPTERS})
set_tests_properties(x_harness_no_popup PROPERTIES TIMEOUT 60 ENVIRONMENT "CN_SANITIZER_DLL_DIR=${CN_SANITIZER_DLL_DIR}")

option(CN_TCK "Register one ctest per openCypher TCK feature file" OFF)
if(CN_TCK)
  execute_process(COMMAND ${Python3_EXECUTABLE} -I ${CN_ADAPTERS}/tck.py --list
                  OUTPUT_VARIABLE tck_list COMMAND_ERROR_IS_FATAL ANY)
  string(REPLACE "\n" ";" tck_list "${tck_list}")
  foreach(entry IN LISTS tck_list)
    if(entry)
      string(REPLACE "|" ";" fields "${entry}")
      list(GET fields 0 feature)
      list(GET fields 1 cases)
      get_filename_component(name ${feature} NAME_WE)
      cn_add_test(c_cypher_tck_${name} COMMAND ${Python3_EXECUTABLE} -I ${CN_ADAPTERS}/tck.py --feature ${feature})
      math(EXPR timeout "${cases} * 10")
      set_tests_properties(c_cypher_tck_${name} PROPERTIES TIMEOUT ${timeout} LABELS tck
                           ENVIRONMENT "CN_SANITIZER_DLL_DIR=${CN_SANITIZER_DLL_DIR}")
    endif()
  endforeach()
endif()

# The openGQL TCK in downloads/opengql-tck-d5f9e882: with -DCN_GQL_TCK=ON, one ctest per feature file, named by its
# folder and file, as two files share a name.
option(CN_GQL_TCK "Register one ctest per openGQL TCK feature file" OFF)
if(CN_GQL_TCK)
  execute_process(COMMAND ${Python3_EXECUTABLE} -I ${CN_ADAPTERS}/gql_tck.py --list
                  OUTPUT_VARIABLE gql_list COMMAND_ERROR_IS_FATAL ANY)
  string(REPLACE "\n" ";" gql_list "${gql_list}")
  foreach(entry IN LISTS gql_list)
    if(entry)
      string(REPLACE "|" ";" fields "${entry}")
      list(GET fields 0 feature)
      list(GET fields 1 cases)
      get_filename_component(name ${feature} NAME_WE)
      get_filename_component(folder ${feature} DIRECTORY)
      get_filename_component(folder ${folder} NAME)
      string(REPLACE "-" "_" folder ${folder})
      cn_add_test(c_gql_tck_${folder}_${name} COMMAND ${Python3_EXECUTABLE} -I ${CN_ADAPTERS}/gql_tck.py --feature ${feature})
      math(EXPR timeout "${cases} * 10")
      set_tests_properties(c_gql_tck_${folder}_${name} PROPERTIES TIMEOUT ${timeout} LABELS gql_tck
                           ENVIRONMENT "CN_SANITIZER_DLL_DIR=${CN_SANITIZER_DLL_DIR}")
    endif()
  endforeach()
endif()

option(CN_GREMLIN_FEATURES "Register one ctest per TinkerPop Gremlin feature file" OFF)
if(CN_GREMLIN_FEATURES)
  execute_process(COMMAND ${Python3_EXECUTABLE} -I ${CN_ADAPTERS}/gremlin.py --list
                  OUTPUT_VARIABLE gremlin_list COMMAND_ERROR_IS_FATAL ANY)
  string(REPLACE "
" ";" gremlin_list "${gremlin_list}")
  foreach(entry IN LISTS gremlin_list)
    if(entry)
      string(REPLACE "|" ";" fields "${entry}")
      list(GET fields 0 feature)
      list(GET fields 1 cases)
      get_filename_component(name ${feature} NAME_WE)
      get_filename_component(folder ${feature} DIRECTORY)
      get_filename_component(folder ${folder} NAME)
      cn_add_test(c_gremlin_features_${folder}_${name} COMMAND ${Python3_EXECUTABLE} -I ${CN_ADAPTERS}/gremlin.py --feature ${feature})
      math(EXPR timeout "300 + ${cases} * 10")
      set_tests_properties(c_gremlin_features_${folder}_${name} PROPERTIES TIMEOUT ${timeout} LABELS gremlin
                           ENVIRONMENT "CN_SANITIZER_DLL_DIR=${CN_SANITIZER_DLL_DIR}")
    endif()
  endforeach()
endif()

# constellation: the engine as a DLL for the adapters' ctypes drivers (CN_LIBRARY=<path>); exports the C API calls they use.
if(WIN32 AND TARGET api)
  add_library(constellation_dll SHARED constellation.def)
  set_target_properties(constellation_dll PROPERTIES LINKER_LANGUAGE C OUTPUT_NAME constellation)
  target_link_libraries(constellation_dll PRIVATE api)
  if(CMAKE_SYSTEM_PROCESSOR MATCHES "AMD64|x86_64")
    target_link_options(constellation_dll PRIVATE LINKER:/machine:x64) # no object of its own names the machine
  endif()
  cn_add_test(u_api_exports COMMAND ${CMAKE_COMMAND} -DNM=${CMAKE_NM} -DLIBRARY=$<TARGET_LINKER_FILE:constellation_dll>
              -DINCLUDE=${CMAKE_SOURCE_DIR}/include -P ${CMAKE_SOURCE_DIR}/tests/harness/api_exports.cmake)
  # The W3C SPARQL query evaluation cases through the DLL; the ones listed in w3c_eval_known.txt are expected to fail.
  file(GLOB rdf_tests LIST_DIRECTORIES true ${CMAKE_SOURCE_DIR}/downloads/rdf-tests-c68f2340/rdf-tests-c68f2340*/sparql)
  list(FILTER rdf_tests EXCLUDE REGEX "\.zip$")
  list(TRANSFORM rdf_tests REPLACE "/sparql$" "")
  if(rdf_tests)
    cn_add_test(c_sparql_w3c_eval COMMAND ${Python3_EXECUTABLE} -I ${CN_ADAPTERS}/w3c.py run ${rdf_tests}
                $<TARGET_FILE:constellation_dll>)
    set_tests_properties(c_sparql_w3c_eval PROPERTIES TIMEOUT 1800
                         ENVIRONMENT "CN_SANITIZER_DLL_DIR=${CN_SANITIZER_DLL_DIR}")
  endif()
endif()
