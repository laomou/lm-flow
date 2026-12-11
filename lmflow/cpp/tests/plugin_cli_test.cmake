cmake_minimum_required(VERSION 3.18)

if(NOT DEFINED CLI OR NOT DEFINED PLUGIN OR NOT DEFINED OTHER_PLUGIN
   OR NOT DEFINED MISMATCH_PLUGIN
   OR NOT DEFINED MISSING_SYMBOL_PLUGIN OR NOT DEFINED TEST_DIR)
  message(FATAL_ERROR "plugin CLI test requires CLI and plugin fixture paths")
endif()

get_filename_component(_cli_name "${CLI}" NAME)
set(_default_bin "${TEST_DIR}/default/bin")
set(_env_bin "${TEST_DIR}/env/bin")
set(_cwd_bin "${TEST_DIR}/cwd/bin")
set(_failure_bin "${TEST_DIR}/failure/bin")
set(_work "${TEST_DIR}/work")
set(_plugin_dir "${TEST_DIR}/plugins")
set(_mismatch_dir "${TEST_DIR}/mismatch")
set(_missing_symbol_dir "${TEST_DIR}/missing-symbol")
set(_duplicate_dir "${TEST_DIR}/duplicate")

file(REMOVE_RECURSE "${TEST_DIR}")
file(MAKE_DIRECTORY "${_default_bin}/kernels" "${_env_bin}" "${_cwd_bin}"
                    "${_failure_bin}" "${_work}" "${_plugin_dir}"
                    "${_mismatch_dir}" "${_missing_symbol_dir}" "${_duplicate_dir}")
file(COPY "${CLI}" DESTINATION "${_default_bin}")
file(COPY "${CLI}" DESTINATION "${_env_bin}")
file(COPY "${CLI}" DESTINATION "${_cwd_bin}")
file(COPY "${CLI}" DESTINATION "${_failure_bin}")

get_filename_component(_plugin_name "${PLUGIN}" NAME)
get_filename_component(_other_name "${OTHER_PLUGIN}" NAME)
get_filename_component(_mismatch_name "${MISMATCH_PLUGIN}" NAME)
get_filename_component(_missing_symbol_name "${MISSING_SYMBOL_PLUGIN}" NAME)
file(COPY "${PLUGIN}" DESTINATION "${_default_bin}/kernels")
file(COPY "${OTHER_PLUGIN}" DESTINATION "${_default_bin}/kernels")
file(COPY "${PLUGIN}" DESTINATION "${_plugin_dir}")
file(COPY "${MISMATCH_PLUGIN}" DESTINATION "${_mismatch_dir}")
file(COPY "${MISSING_SYMBOL_PLUGIN}" DESTINATION "${_missing_symbol_dir}")
file(COPY "${PLUGIN}" DESTINATION "${_duplicate_dir}")
configure_file("${PLUGIN}" "${_duplicate_dir}/copy-${_plugin_name}" COPYONLY)

file(WRITE "${_work}/input.txt" "1\n2\n3\n")
file(WRITE "${_work}/scale.yaml" [=[
nodes:
  - name: source
    kernel: FileSource
    output_ports: [values]
    options: {path: input.txt}
  - name: scale
    kernel: PluginScale
    input_ports: [values]
    output_ports: [scaled]
    options: {delta: 10}
  - name: other
    kernel: PluginOther
    input_ports: [scaled]
    output_ports: [result]
    options: {delta: 100}
  - name: sink
    kernel: FileSink
    input_ports: [result]
    options: {path: output.txt}
]=])
file(WRITE "${_work}/typed.yaml" [=[
nodes:
  - name: source
    kernel: PluginTypedSource
    output_ports: [value]
  - name: sink
    kernel: PluginTypedSink
    input_ports: [value]
]=])

function(_expect_success _bin _workdir _out_var _err_var)
  unset(ENV{LMFLOW_KERNEL_PATH})
  execute_process(
    COMMAND "${_bin}" ${ARGN}
    WORKING_DIRECTORY "${_workdir}"
    RESULT_VARIABLE _result
    OUTPUT_VARIABLE _out
    ERROR_VARIABLE _err)
  if(NOT _result EQUAL 0)
    message(FATAL_ERROR "command failed (${_result}): ${_bin} ${ARGN}\n${_out}\n${_err}")
  endif()
  set(${_out_var} "${_out}" PARENT_SCOPE)
  set(${_err_var} "${_err}" PARENT_SCOPE)
endfunction()

function(_expect_failure _bin _plugin_path _pattern _workdir)
  set(ENV{LMFLOW_KERNEL_PATH} "${_plugin_path}")
  execute_process(
    COMMAND "${_bin}" kernels --json
    WORKING_DIRECTORY "${_workdir}"
    RESULT_VARIABLE _result
    OUTPUT_VARIABLE _out
    ERROR_VARIABLE _err)
  if(_result EQUAL 0)
    message(FATAL_ERROR "command unexpectedly succeeded: ${_bin} kernels --json\n${_out}")
  endif()
  string(REGEX MATCH "${_pattern}" _matched "${_out}${_err}")
  if(_matched STREQUAL "")
    message(FATAL_ERROR "missing error '${_pattern}': ${_out}${_err}")
  endif()
endfunction()

# Default discovery: kernels/ next to the executable.
_expect_success("${_default_bin}/${_cli_name}" "${_work}" _out _err kernels --json)
foreach(_name PluginScale PluginOther PluginTypedSource PluginTypedSink PluginExtraSource)
  string(FIND "${_out}" "\"${_name}\"" _position)
  if(_position EQUAL -1)
    message(FATAL_ERROR "default discovery did not list ${_name}: ${_out}${_err}")
  endif()
endforeach()

# check-config loads plugins but does not instantiate them.
_expect_success("${_default_bin}/${_cli_name}" "${_work}" _out _err
                check-config "${_work}/scale.yaml" --json)
string(FIND "${_out}" "\"ok\":true" _position)
if(_position EQUAL -1)
  message(FATAL_ERROR "check-config did not accept PluginScale: ${_out}${_err}")
endif()

# Exercise the registered kernel vtable and its options.
_expect_success("${_default_bin}/${_cli_name}" "${_work}" _out _err
                run "${_work}/scale.yaml" --json)
file(READ "${_work}/output.txt" _output)
if(NOT _output STREQUAL "111\n112\n113\n")
  message(FATAL_ERROR "PluginScale produced '${_output}'")
endif()
string(FIND "${_out}" "plugin.scaled\":3" _position)
if(_position EQUAL -1)
  message(FATAL_ERROR "PluginScale counter missing: ${_out}${_err}")
endif()
string(FIND "${_out}" "plugin.other_values\":3" _position)
if(_position EQUAL -1)
  message(FATAL_ERROR "PluginOther counter missing: ${_out}${_err}")
endif()

# Custom C++ types cross the plugin/host boundary through the C ABI.
_expect_success("${_default_bin}/${_cli_name}" "${_work}" _out _err
                run "${_work}/typed.yaml" --json)
string(FIND "${_out}" "plugin.typed_values\":42" _position)
if(_position EQUAL -1)
  message(FATAL_ERROR "typed plugin counter missing: ${_out}${_err}")
endif()

# Explicit search paths work without an executable-adjacent kernels/ directory.
set(ENV{LMFLOW_KERNEL_PATH} "${_plugin_dir}")
execute_process(
  COMMAND "${_env_bin}/${_cli_name}" kernels --json
  WORKING_DIRECTORY "${_work}"
  RESULT_VARIABLE _result
  OUTPUT_VARIABLE _out
  ERROR_VARIABLE _err)
if(NOT _result EQUAL 0)
  message(FATAL_ERROR "environment discovery failed: ${_out}${_err}")
endif()
string(FIND "${_out}" "\"PluginScale\"" _position)
if(_position EQUAL -1)
  message(FATAL_ERROR "environment discovery did not list PluginScale: ${_out}${_err}")
endif()

# The same canonical plugin reached through both roots is loaded only once.
set(ENV{LMFLOW_KERNEL_PATH} "${_default_bin}/kernels")
execute_process(
  COMMAND "${_default_bin}/${_cli_name}" kernels --json
  WORKING_DIRECTORY "${_work}"
  RESULT_VARIABLE _result
  OUTPUT_VARIABLE _out
  ERROR_VARIABLE _err)
if(NOT _result EQUAL 0)
  message(FATAL_ERROR "deduplicated discovery failed: ${_out}${_err}")
endif()

# Never scan the current working directory implicitly, including through
# empty LMFLOW_KERNEL_PATH entries (the whole value or a trailing separator).
if(WIN32)
  set(_path_separator ";")
else()
  set(_path_separator ":")
endif()
foreach(_empty_path "" "${_work}${_path_separator}")
  set(ENV{LMFLOW_KERNEL_PATH} "${_empty_path}")
  execute_process(
    COMMAND "${_cwd_bin}/${_cli_name}" kernels --json
    WORKING_DIRECTORY "${_plugin_dir}"
    RESULT_VARIABLE _result
    OUTPUT_VARIABLE _out
    ERROR_VARIABLE _err)
  if(NOT _result EQUAL 0)
    message(FATAL_ERROR "clean CWD invocation failed: ${_out}${_err}")
  endif()
  string(FIND "${_out}" "PluginScale" _position)
  if(NOT _position EQUAL -1)
    message(FATAL_ERROR "CWD was searched for plugins: ${_out}")
  endif()
endforeach()

_expect_failure("${_failure_bin}/${_cli_name}" "${_mismatch_dir}"
                "ABI version 2, expected 1" "${_work}")
_expect_failure("${_failure_bin}/${_cli_name}" "${_missing_symbol_dir}"
                "does not export lmflow_kernel_plugin_abi_version" "${_work}")
_expect_failure("${_failure_bin}/${_cli_name}" "${_duplicate_dir}"
                "(registered more than once|already registered)" "${_work}")

message(STATUS "plugin CLI integration test passed")
