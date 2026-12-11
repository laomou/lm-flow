# cpp/tests —— C++ 测试。由根 CMakeLists add_subdirectory 进来。

# ---- Header-only kernel API tests ----
# flow.hpp 的 Kernel/Packet/Context/Contract 糖层测试:纯头,不链引擎。
add_executable(flow_hpp_test flow_hpp_test.cc)
target_include_directories(flow_hpp_test PRIVATE "${LMFLOW_SRC}/include")
add_test(NAME flow_hpp_test COMMAND flow_hpp_test)

# buffer_util.hpp 的 F16 软件转换测试:同样纯头、不链引擎(只用 inline 函数)。
# 期望值是硬编码的 IEEE 754 位模式,不依赖 `_Float16` —— 故在 MSVC / arm64 上同样有效。
add_executable(buffer_util_test buffer_util_test.cc)
target_include_directories(buffer_util_test
  PRIVATE "${LMFLOW_SRC}/include" "${LMFLOW_SRC}/cpp/kernels")
add_test(NAME buffer_util_test COMMAND buffer_util_test)

# ---- Engine-linked C ABI tests ----
# 链接完整产物后，bundled C++ kernels 应靠静态注册自动可用，宿主不调用任何注册函数。
add_executable(auto_register_test auto_register_test.cc)
target_include_directories(auto_register_test PRIVATE "${LMFLOW_SRC}/include")
target_link_libraries(auto_register_test PRIVATE lmflow::lmflow)
add_dependencies(auto_register_test flow_engine)
add_test(NAME auto_register_test COMMAND auto_register_test)

add_executable(compute_scalar_graph_test compute_scalar_graph_test.cc)
target_include_directories(compute_scalar_graph_test PRIVATE "${LMFLOW_SRC}/include")
target_link_libraries(compute_scalar_graph_test PRIVATE lmflow::lmflow)
add_dependencies(compute_scalar_graph_test flow_engine)
add_test(NAME compute_scalar_graph_test COMMAND compute_scalar_graph_test)

add_executable(invert_graph_test invert_graph_test.cc)
target_include_directories(invert_graph_test PRIVATE "${LMFLOW_SRC}/include")
target_link_libraries(invert_graph_test PRIVATE lmflow::lmflow)
add_dependencies(invert_graph_test flow_engine)
add_test(NAME invert_graph_test COMMAND invert_graph_test)

add_executable(numeric_boundary_test
  numeric_boundary_test.cc
  "${LMFLOW_SRC}/cpp/tests/kernels/feedback_add.cc"
  "${LMFLOW_SRC}/cpp/tests/kernels/batch_sum.cc"
  "${LMFLOW_SRC}/cpp/tests/kernels/stringify.cc")
target_include_directories(numeric_boundary_test PRIVATE
  "${LMFLOW_SRC}/include" "${LMFLOW_SRC}/cpp/kernels")
target_link_libraries(numeric_boundary_test PRIVATE lmflow::lmflow)
add_dependencies(numeric_boundary_test flow_engine)
add_test(NAME numeric_boundary_test COMMAND numeric_boundary_test)

# Deterministic output-allocation failure injection for the buffer kernels.  Compile
# the kernel sources into this test only, replacing lmflow_packet_new_buffer with a
# stub; link lmflow::core so the bundled kernel archive is not pulled in twice.
add_executable(buffer_allocation_failure_test
  buffer_allocation_failure_test.cc
  "${LMFLOW_SRC}/cpp/kernels/cast.cc"
  "${LMFLOW_SRC}/cpp/kernels/affine.cc"
  "${LMFLOW_SRC}/cpp/kernels/clamp.cc")
target_include_directories(buffer_allocation_failure_test PRIVATE
  "${LMFLOW_SRC}/include" "${LMFLOW_SRC}/cpp/kernels")
target_compile_definitions(buffer_allocation_failure_test PRIVATE
  lmflow_packet_new_buffer=lmflow_test_new_buffer)
target_link_libraries(buffer_allocation_failure_test PRIVATE lmflow::core)
add_dependencies(buffer_allocation_failure_test flow_engine)
add_test(NAME buffer_allocation_failure_test COMMAND buffer_allocation_failure_test)

# ---- C++ RAII host API tests ----
add_executable(host_raii_test host_raii_test.cc)
target_include_directories(host_raii_test PRIVATE "${LMFLOW_SRC}/include")
target_link_libraries(host_raii_test PRIVATE lmflow::lmflow)
add_dependencies(host_raii_test flow_engine)
add_test(NAME host_raii_test COMMAND host_raii_test)

add_executable(packet_transfer_test packet_transfer_test.cc)
target_include_directories(packet_transfer_test PRIVATE "${LMFLOW_SRC}/include")
target_link_libraries(packet_transfer_test PRIVATE lmflow::lmflow)
add_dependencies(packet_transfer_test flow_engine)
add_test(NAME packet_transfer_test COMMAND packet_transfer_test)

# Rust-native Mat through the C ABI and C++ RAII wrapper.
add_executable(mat_test mat_test.cc)
target_include_directories(mat_test PRIVATE "${LMFLOW_SRC}/include")
target_link_libraries(mat_test PRIVATE lmflow::lmflow)
add_dependencies(mat_test flow_engine)
add_test(NAME mat_test COMMAND mat_test)

if(LMFLOW_BUILD_CLI)
  configure_file("${LMFLOW_ROOT}/lmflow/examples/cli/task.yaml"
      "${CMAKE_CURRENT_BINARY_DIR}/cli_example/task.yaml" COPYONLY)
  configure_file("${LMFLOW_ROOT}/lmflow/examples/cli/input.txt"
      "${CMAKE_CURRENT_BINARY_DIR}/cli_example/input.txt" COPYONLY)
  add_test(NAME lmflow_cli_smoke
      COMMAND "${CMAKE_COMMAND}"
              "-DCLI=${_lmflow_cli_binary}"
              "-DPLUGIN_MODE=${LMFLOW_BUILD_KERNEL_PLUGINS}"
              "-DEXAMPLE_DIR=${CMAKE_CURRENT_BINARY_DIR}/cli_example"
              -P "${CMAKE_CURRENT_SOURCE_DIR}/cli_smoke.cmake")
  set_tests_properties(lmflow_cli_smoke PROPERTIES LABELS "cli")

  # Out-of-tree kernel plugins: build fixtures that resolve the host C ABI at
  # runtime, then exercise the real CLI discovery/loading path.
  set(_plugin_fixture_dir "${CMAKE_CURRENT_BINARY_DIR}/plugin_fixtures")
  file(MAKE_DIRECTORY "${_plugin_fixture_dir}")

  add_library(lmflow_plugin_fixture MODULE
    "${CMAKE_CURRENT_SOURCE_DIR}/kernels/plugin_fixture.cc"
    "${CMAKE_CURRENT_SOURCE_DIR}/kernels/plugin_extra.cc")
  set_target_properties(lmflow_plugin_fixture PROPERTIES
    PREFIX ""
    OUTPUT_NAME "lmflow_plugin_fixture"
    LIBRARY_OUTPUT_DIRECTORY "${_plugin_fixture_dir}"
    RUNTIME_OUTPUT_DIRECTORY "${_plugin_fixture_dir}")
  target_include_directories(lmflow_plugin_fixture PRIVATE "${LMFLOW_SRC}/include")
  add_dependencies(lmflow_plugin_fixture lmflow_cli)
  if(WIN32)
    target_link_libraries(lmflow_plugin_fixture PRIVATE "${_lmflow_cli_import_lib}")
  elseif(APPLE)
    target_link_options(lmflow_plugin_fixture PRIVATE
      "-Wl,-undefined,dynamic_lookup")
  endif()

  # A second independent DSO must get its own registration state. This catches
  # ELF symbol interposition between plugins built from the same inline header.
  add_library(lmflow_plugin_other MODULE
    "${CMAKE_CURRENT_SOURCE_DIR}/kernels/plugin_other.cc")
  set_target_properties(lmflow_plugin_other PROPERTIES
    PREFIX ""
    OUTPUT_NAME "lmflow_plugin_other"
    LIBRARY_OUTPUT_DIRECTORY "${_plugin_fixture_dir}"
    RUNTIME_OUTPUT_DIRECTORY "${_plugin_fixture_dir}")
  target_include_directories(lmflow_plugin_other PRIVATE "${LMFLOW_SRC}/include")
  add_dependencies(lmflow_plugin_other lmflow_cli)
  if(WIN32)
    target_link_libraries(lmflow_plugin_other PRIVATE "${_lmflow_cli_import_lib}")
  elseif(APPLE)
    target_link_options(lmflow_plugin_other PRIVATE
      "-Wl,-undefined,dynamic_lookup")
  endif()

  add_library(lmflow_plugin_abi_mismatch MODULE
    "${CMAKE_CURRENT_SOURCE_DIR}/kernels/plugin_abi_mismatch.cc")
  set_target_properties(lmflow_plugin_abi_mismatch PROPERTIES
    PREFIX ""
    OUTPUT_NAME "lmflow_plugin_abi_mismatch"
    LIBRARY_OUTPUT_DIRECTORY "${_plugin_fixture_dir}"
    RUNTIME_OUTPUT_DIRECTORY "${_plugin_fixture_dir}")
  target_include_directories(lmflow_plugin_abi_mismatch PRIVATE "${LMFLOW_SRC}/include")

  add_library(lmflow_plugin_missing_symbol MODULE
    "${CMAKE_CURRENT_SOURCE_DIR}/kernels/plugin_missing_symbol.cc")
  set_target_properties(lmflow_plugin_missing_symbol PROPERTIES
    PREFIX ""
    OUTPUT_NAME "lmflow_plugin_missing_symbol"
    LIBRARY_OUTPUT_DIRECTORY "${_plugin_fixture_dir}"
    RUNTIME_OUTPUT_DIRECTORY "${_plugin_fixture_dir}")

  # CMake emits .so for MODULE targets on macOS by default, but the CLI scans
  # the native dylib suffix. Keep fixture names consistent with host discovery.
  if(APPLE)
    set_property(TARGET lmflow_plugin_fixture lmflow_plugin_other
                 lmflow_plugin_abi_mismatch lmflow_plugin_missing_symbol
                 APPEND PROPERTY SUFFIX ".dylib")
  endif()

  add_test(NAME kernel_plugin_cli
    COMMAND "${CMAKE_COMMAND}"
            "-DCLI=${_lmflow_cli_binary}"
            "-DPLUGIN=$<TARGET_FILE:lmflow_plugin_fixture>"
            "-DOTHER_PLUGIN=$<TARGET_FILE:lmflow_plugin_other>"
            "-DMISMATCH_PLUGIN=$<TARGET_FILE:lmflow_plugin_abi_mismatch>"
            "-DMISSING_SYMBOL_PLUGIN=$<TARGET_FILE:lmflow_plugin_missing_symbol>"
            "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/plugin_cli_test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/plugin_cli_test.cmake")
  set_tests_properties(kernel_plugin_cli PROPERTIES LABELS "cli;plugins")
endif()

# Image I/O kernels through the real Graph/Kernel path, including Block composition.
add_executable(image_io_graph_test image_io_graph_test.cc)
target_include_directories(image_io_graph_test PRIVATE
  "${LMFLOW_SRC}/include" "${LMFLOW_ROOT}/third_party/stb")
target_link_libraries(image_io_graph_test PRIVATE lmflow::lmflow)
add_dependencies(image_io_graph_test flow_engine)
add_test(NAME image_io_graph_test COMMAND image_io_graph_test)

# Optional FFmpeg audio/video kernels: exercise real encode/decode graphs without
# requiring the ffmpeg executable or external media fixtures.
if(LMFLOW_BUILD_FFMPEG_KERNELS OR LMFLOW_BUILD_FFMPEG_PLUGINS)
  add_executable(ffmpeg_graph_test ffmpeg_graph_test.cc)
  target_include_directories(ffmpeg_graph_test PRIVATE
    "${LMFLOW_SRC}/include" "${LMFLOW_SRC}/cpp/kernels")
  if(LMFLOW_BUILD_FFMPEG_PLUGINS)
    # Plugin mode keeps the wrappers out of the static archive. Compile them
    # into this codec test only, with normal direct registration.
    file(GLOB _ffmpeg_test_sources CONFIGURE_DEPENDS
         "${LMFLOW_SRC}/cpp/kernels/audio/*.cc"
         "${LMFLOW_SRC}/cpp/kernels/video/*.cc")
    target_sources(ffmpeg_graph_test PRIVATE
      ${_ffmpeg_test_sources} "${LMFLOW_SRC}/cpp/abi_assert.cc")
    target_link_libraries(ffmpeg_graph_test PRIVATE lmflow::core PkgConfig::FFMPEG)
  else()
    target_link_libraries(ffmpeg_graph_test PRIVATE lmflow::lmflow PkgConfig::FFMPEG)
  endif()
  add_dependencies(ffmpeg_graph_test flow_engine)
  add_test(NAME ffmpeg_graph_test COMMAND ffmpeg_graph_test)
  set_tests_properties(ffmpeg_graph_test PROPERTIES LABELS "ffmpeg")

  if(LMFLOW_BUILD_FFMPEG_PLUGINS)
    set(_ffmpeg_fixture_dir "${CMAKE_CURRENT_BINARY_DIR}/ffmpeg_plugin_media")
    add_test(NAME ffmpeg_plugin_fixture
      COMMAND ffmpeg_graph_test --fixture-wav
              "${_ffmpeg_fixture_dir}/input.wav")
    set_tests_properties(ffmpeg_plugin_fixture PROPERTIES
      LABELS "ffmpeg;plugins" FIXTURES_SETUP ffmpeg_plugin_media)
    add_test(NAME ffmpeg_plugin_video_fixture
      COMMAND ffmpeg_graph_test --fixture-h264
              "${_ffmpeg_fixture_dir}/input-h264.mp4")
    set_tests_properties(ffmpeg_plugin_video_fixture PROPERTIES
      LABELS "ffmpeg;plugins" FIXTURES_SETUP ffmpeg_plugin_media)
    add_test(NAME ffmpeg_plugin_cli
      COMMAND "${CMAKE_COMMAND}"
              "-DCLI=${_lmflow_cli_binary}"
              "-DCLI_NAME=lmflow${CMAKE_EXECUTABLE_SUFFIX}"
              "-DAUDIO_PLUGIN=$<TARGET_FILE:lmflow_audio_plugin>"
              "-DVIDEO_PLUGIN=$<TARGET_FILE:lmflow_video_plugin>"
              "-DWAV=${_ffmpeg_fixture_dir}/input.wav"
              "-DH264=${_ffmpeg_fixture_dir}/input-h264.mp4"
              "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/ffmpeg_plugin_cli"
              -P "${CMAKE_CURRENT_SOURCE_DIR}/ffmpeg_plugin_cli_test.cmake")
    set_tests_properties(ffmpeg_plugin_cli PROPERTIES
      LABELS "ffmpeg;cli;plugins" FIXTURES_REQUIRED ffmpeg_plugin_media)
  endif()
endif()
