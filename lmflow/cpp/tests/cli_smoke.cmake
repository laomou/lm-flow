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

if(EXPECT_OPENCV_KERNELS)
  foreach(kernel ImReadKernel ImWriteKernel ImEncodeKernel ImDecodeKernel)
    string(FIND "${kernels_stdout}" "\"name\":\"${kernel}\"" kernel_pos)
    if(kernel_pos EQUAL -1)
      message(FATAL_ERROR "OpenCV ${kernel} missing from discovery: ${kernels_stdout}")
    endif()
  endforeach()

  if(NOT DEFINED IMAGE_EXAMPLE_DIR)
    message(FATAL_ERROR "IMAGE_EXAMPLE_DIR is required for OpenCV kernels")
  endif()
  execute_process(
    COMMAND "${CLI}" run "${IMAGE_EXAMPLE_DIR}/task.yaml" --json
    RESULT_VARIABLE image_run_result
    OUTPUT_VARIABLE image_run_stdout
    ERROR_VARIABLE image_run_stderr)
  if(NOT image_run_result EQUAL 0)
    message(FATAL_ERROR "lmflow image example failed (${image_run_result}): ${image_run_stderr}\n${image_run_stdout}")
  endif()
  if(NOT image_run_stdout MATCHES "\"ok\":true")
    message(FATAL_ERROR "lmflow image example did not report success: ${image_run_stdout}")
  endif()

  set(image_output "${IMAGE_EXAMPLE_DIR}/output.png")
  if(NOT EXISTS "${image_output}")
    message(FATAL_ERROR "image example did not create ${image_output}")
  endif()
  file(SIZE "${image_output}" image_output_size)
  if(image_output_size EQUAL 0)
    message(FATAL_ERROR "image example created an empty output image")
  endif()
endif()
