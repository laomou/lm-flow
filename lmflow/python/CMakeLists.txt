# python —— pybind11 扩展 _lmflow(由 CMake 编;pybind11 用 third_party 的 git submodule)。
# 只在根 CMakeLists 以 -DLMFLOW_BUILD_PYTHON=ON 时被 add_subdirectory 进来
# (scikit-build-core 出 wheel 时会开这个开关)。

set(PYBIND11_FINDPYTHON ON)  # 让 pybind11 用现代 FindPython
find_package(Python REQUIRED COMPONENTS Interpreter Development.Module)

# pybind11:vendored git submodule(仓库根 third_party/pybind11),不从 pip 抓。
add_subdirectory("${LMFLOW_ROOT}/third_party/pybind11" pybind11)

# numpy 头:numpy 是运行时依赖(不 vendor),从当前 Python 的 numpy 取 include 路径。
execute_process(
  COMMAND "${Python_EXECUTABLE}" -c "import numpy; print(numpy.get_include())"
  OUTPUT_VARIABLE NUMPY_INCLUDE OUTPUT_STRIP_TRAILING_WHITESPACE
  RESULT_VARIABLE _np_rc)
if(NOT _np_rc EQUAL 0)
  message(FATAL_ERROR "lmflow: 找不到 numpy(编扩展需要 numpy 头)。请 pip install numpy")
endif()

# The extension is a thin host. Base/image kernels live in a plugin, and the
# optional FFmpeg audio/video kernels live in separate plugins.
set(_srcs src/bindings.cc src/kernel_plugin.cc)
if(LMFLOW_WITH_CV_TEST)
  # 测试专用:把 CV 算子(链 OpenCV)也编进扩展,让 Python 能调用 CvInvertTest。
  list(APPEND _srcs "${LMFLOW_SRC}/cpp/tests/cv_test_register.cc")
endif()

# 不启用 pybind11 默认附加的 LTO/strip。扩展主体只是薄绑定，Rust 引擎仍按自身
# profile 优化；这里开 GCC full LTO 只会产生串行 LTRANS job 提示并拖慢 wheel 构建。
pybind11_add_module(_lmflow NO_EXTRAS ${_srcs})
target_include_directories(_lmflow PRIVATE "${LMFLOW_SRC}/include" "${NUMPY_INCLUDE}")
target_link_libraries(_lmflow PRIVATE lmflow::core)
add_dependencies(_lmflow lmflow_python_cpp_plugin)
set_target_properties(_lmflow PROPERTIES INSTALL_RPATH "$ORIGIN")
if(APPLE)
  set_property(TARGET _lmflow PROPERTY INSTALL_RPATH "@loader_path")
endif()
add_dependencies(_lmflow flow_engine)  # cargo 先出库再链

if(LMFLOW_WITH_CV_TEST)
  target_compile_definitions(_lmflow PRIVATE LMFLOW_WITH_CV_TEST)
  target_include_directories(_lmflow PRIVATE "${LMFLOW_SRC}/cpp/tests")
  target_link_libraries(_lmflow PRIVATE lmflow_opencv_support)
endif()

# 装进 wheel 的 lmflow 包:scikit-build-core 把 install 产物打进 wheel 的 lmflow/。
install(TARGETS _lmflow lmflow_core_shared lmflow_python_cpp_plugin DESTINATION lmflow)
if(_lmflow_build_python_ffmpeg_plugins)
  install(TARGETS lmflow_ffmpeg_audio_plugin lmflow_ffmpeg_video_plugin
          LIBRARY DESTINATION lmflow/kernels)
endif()
