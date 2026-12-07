# Runs one fmt fuzz target from a fresh copy of its seeds, so every ctest run starts from the same corpus and
# libFuzzer writes the inputs it finds into the build tree, never into the checked-in seeds.
#   cmake -DFUZZER=<exe> -DSEEDS=<dir or empty> -DWORK=<dir> [-DRUNS=<n>] -P run_fuzz.cmake
if(NOT RUNS)
  set(RUNS 200000)
endif()
file(REMOVE_RECURSE ${WORK})
file(MAKE_DIRECTORY ${WORK})
if(SEEDS)
  file(COPY ${SEEDS}/ DESTINATION ${WORK})
endif()
execute_process(COMMAND ${FUZZER} -seed=1 -runs=${RUNS} -max_len=4200 -artifact_prefix=${WORK}/../ ${WORK}
                RESULT_VARIABLE result)
if(NOT result EQUAL 0)
  message(FATAL_ERROR "${FUZZER} failed: ${result}")
endif()
