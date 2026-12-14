# The helpers of the CLI test scripts, run as cmake -DCLI=<program> -DSCRATCH=<directory> -P <script>: a scratch
# database name, the options every run takes, run and expect.
file(MAKE_DIRECTORY ${SCRATCH})
string(RANDOM LENGTH 8 tag)
set(db ${SCRATCH}/cli_${tag}.cndb)
# With -DCAPPED=1 (f_mem_process_cap) every run is under the CLI's own process cap instead of the engine bound.
if(CAPPED)
  set(common --memory 64m --threads 2 --allow-unverified-fs)
else()
  set(common --memory-scope engine --memory 64m --threads 2 --allow-unverified-fs)
endif()

# execute_process gives the output without its carriage returns, so CSV's line ends are compared as newlines.
function(expect what code out_want)
  string(REPLACE "\r" "" out_want "${out_want}")
  if(NOT "${run_code}" STREQUAL "${code}")
    message(SEND_ERROR "${what}: exit code ${run_code}, want ${code}\nstdout: ${run_out}\nstderr: ${run_err}")
  endif()
  if(NOT "${out_want}" STREQUAL "-" AND NOT "${run_out}" STREQUAL "${out_want}")
    message(SEND_ERROR "${what}: stdout [${run_out}], want [${out_want}]\nstderr: ${run_err}")
  endif()
endfunction()

# Standard error of the last run matches the regular expression.
function(expect_err what regex)
  if(NOT "${run_err}" MATCHES "${regex}")
    message(SEND_ERROR "${what}: stderr [${run_err}] does not match [${regex}]")
  endif()
endfunction()

macro(run)
  execute_process(COMMAND ${CLI} ${ARGN} RESULT_VARIABLE run_code OUTPUT_VARIABLE run_out ERROR_VARIABLE run_err
                  ENCODING UTF8)
endmacro()
