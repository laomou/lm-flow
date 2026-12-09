if(NOT DEFINED CLI OR NOT DEFINED EXAMPLE_DIR)
  message(FATAL_ERROR "CLI and EXAMPLE_DIR are required")
endif()

execute_process(
  COMMAND "${CLI}" kernels --json
  RESULT_VARIABLE kernels_result
  OUTPUT_VARIABLE kernels_stdout
  ERROR_VARIABLE kernels_stderr)
if(NOT kernels_result EQUAL 0)
  message(FATAL_ERROR "lmflow kernels --json failed (${kernels_result}): ${kernels_stderr}")
endif()
if(NOT kernels_stdout MATCHES "\"name\":\"ScaleKernel\"" OR
   NOT kernels_stdout MATCHES "\"language\":\"C\\+\\+\"")
  message(FATAL_ERROR "C++ ScaleKernel missing from kernel discovery: ${kernels_stdout}")
endif()

execute_process(
  COMMAND "${CLI}" run "${EXAMPLE_DIR}/task.yaml" --json
  RESULT_VARIABLE run_result
  OUTPUT_VARIABLE run_stdout
  ERROR_VARIABLE run_stderr)
if(NOT run_result EQUAL 0)
  message(FATAL_ERROR "lmflow run example failed (${run_result}): ${run_stderr}\n${run_stdout}")
endif()
if(NOT run_stdout MATCHES "\"ok\":true")
  message(FATAL_ERROR "lmflow run example did not report success: ${run_stdout}")
endif()

file(READ "${EXAMPLE_DIR}/output.txt" actual)
if(NOT actual STREQUAL "3\n6\n9\n12\n")
  message(FATAL_ERROR "unexpected example output: ${actual}")
endif()
