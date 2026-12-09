# Cargo builds the pure Rust static core. CMake builds the optional C++ kernels
# and exposes static/shared variants selected by LMFLOW_BUILD_SHARED_LIBS.

set(_lmflow_optimized "$<OR:$<CONFIG:Release>,$<CONFIG:RelWithDebInfo>,$<CONFIG:MinSizeRel>>")

if(MSVC)
  set(LMFLOW_CORE_BUILD_FILENAME "lmflow.lib")
  set(LMFLOW_CORE_INSTALL_FILENAME "lmflow_core_static.lib")
else()
  set(LMFLOW_CORE_BUILD_FILENAME "liblmflow.a")
  set(LMFLOW_CORE_INSTALL_FILENAME "liblmflow_core.a")
endif()

if(LMFLOW_RUST_TARGET)
  set(_lmflow_rust_target_dir "${LMFLOW_SRC}/core/target/${LMFLOW_RUST_TARGET}")
  set(_lmflow_rust_target_args --target "${LMFLOW_RUST_TARGET}")
else()
  set(_lmflow_rust_target_dir "${LMFLOW_SRC}/core/target")
  set(_lmflow_rust_target_args)
endif()
set(LMFLOW_CORE_LIB
    "${_lmflow_rust_target_dir}/$<IF:${_lmflow_optimized},release,debug>/${LMFLOW_CORE_BUILD_FILENAME}")
set(_lmflow_core_debug "${_lmflow_rust_target_dir}/debug/${LMFLOW_CORE_BUILD_FILENAME}")
set(_lmflow_core_release "${_lmflow_rust_target_dir}/release/${LMFLOW_CORE_BUILD_FILENAME}")

find_program(CARGO cargo REQUIRED)
find_package(Threads REQUIRED)

add_custom_target(flow_engine ALL
  BYPRODUCTS "${LMFLOW_CORE_LIB}"
  COMMAND ${CARGO} build "$<${_lmflow_optimized}:--release>" ${_lmflow_rust_target_args}
  WORKING_DIRECTORY "${LMFLOW_SRC}/core"
  COMMENT "cargo build ($<IF:${_lmflow_optimized},release,dev> profile) — pure Rust core"
  COMMAND_EXPAND_LISTS VERBATIM USES_TERMINAL)

add_library(lmflow_core_static STATIC IMPORTED GLOBAL)
set_target_properties(lmflow_core_static PROPERTIES
  IMPORTED_CONFIGURATIONS "DEBUG;RELEASE"
  IMPORTED_LOCATION_DEBUG "${_lmflow_core_debug}"
  IMPORTED_LOCATION_RELEASE "${_lmflow_core_release}"
  IMPORTED_LOCATION "${_lmflow_core_debug}"
  MAP_IMPORTED_CONFIG_RELWITHDEBINFO Release
  MAP_IMPORTED_CONFIG_MINSIZEREL Release)
target_include_directories(lmflow_core_static INTERFACE
  "$<BUILD_INTERFACE:${LMFLOW_SRC}/include>"
  "$<INSTALL_INTERFACE:include>")
target_link_libraries(lmflow_core_static INTERFACE Threads::Threads)
if(WIN32)
  # Rust std uses WaitOnAddress / WakeByAddress* for Windows synchronization.
  target_link_libraries(lmflow_core_static INTERFACE kernel32 ntdll userenv ws2_32 dbghelp synchronization)
else()
  target_link_libraries(lmflow_core_static INTERFACE ${CMAKE_DL_LIBS} m)
endif()
if(MSVC)
  target_compile_options(lmflow_core_static INTERFACE /MD)
endif()
add_library(lmflow::core_static ALIAS lmflow_core_static)

function(_lmflow_whole_archive target)
  set(_libraries ${ARGN})
  if(MSVC)
    target_link_libraries(${target} PRIVATE ${_libraries})
    foreach(_library IN LISTS _libraries)
      target_link_options(${target} PRIVATE "/WHOLEARCHIVE:$<TARGET_FILE:${_library}>")
    endforeach()
  elseif(APPLE)
    target_link_libraries(${target} PRIVATE ${_libraries})
    foreach(_library IN LISTS _libraries)
      target_link_options(${target} PRIVATE
        "SHELL:-Wl,-force_load,$<TARGET_FILE:${_library}>")
    endforeach()
  else()
    target_link_libraries(${target} PRIVATE
      "-Wl,--whole-archive" ${_libraries} "-Wl,--no-whole-archive")
  endif()
endfunction()

function(_lmflow_interface_whole_archive target library)
  if(MSVC)
    target_link_libraries(${target} INTERFACE ${library})
    target_link_options(${target} INTERFACE "/WHOLEARCHIVE:$<TARGET_FILE:${library}>")
  elseif(APPLE)
    target_link_libraries(${target} INTERFACE ${library})
    target_link_options(${target} INTERFACE
      "SHELL:-Wl,-force_load,$<TARGET_FILE:${library}>")
  else()
    # 括号必须是**原子**的:把 --whole-archive / 档案 / --no-whole-archive 作为
    # target_link_libraries 的三个独立条目时,CMake 不保证它们在命令行上相邻,而且会把
    # 重复的裸标志去重。于是**两个**这样的 INTERFACE 目标出现在同一链接闭包里就会塌:
    # 实测 Android 上出现过「档案被提到括号外、括号变空」,静态注册随之静默消失
    # (症状是 `kernel ... not registered`,而 x86 上同一份 CMake 恰好排对、看不出问题)。
    # 用 SHELL: 把三个 token 连同 $<TARGET_FILE:> 放进一条 link option,它们就不可分离,
    # 也不会被跨目标去重 —— 与上面 MSVC / APPLE 两支同一思路。
    target_link_libraries(${target} INTERFACE ${library})
    target_link_options(${target} INTERFACE
      "SHELL:-Wl,--whole-archive $<TARGET_FILE:${library}> -Wl,--no-whole-archive")
  endif()
endfunction()

function(_lmflow_add_windows_exports target)
  if(NOT MSVC)
    return()
  endif()

  file(STRINGS "${LMFLOW_SRC}/include/lmflow/flow.h" _lmflow_header_lines
       REGEX "^[A-Za-z_][A-Za-z0-9_ *]*lmflow_[a-z_0-9]+\\(")
  set(_lmflow_exports)
  foreach(_line IN LISTS _lmflow_header_lines)
    string(REGEX MATCH "lmflow_[a-z_0-9]+" _symbol "${_line}")
    if(_symbol)
      list(APPEND _lmflow_exports "${_symbol}")
    endif()
  endforeach()
  list(REMOVE_DUPLICATES _lmflow_exports)
  list(SORT _lmflow_exports)

  set(_def "${CMAKE_CURRENT_BINARY_DIR}/${target}.def")
  file(WRITE "${_def}" "EXPORTS\n")
  foreach(_symbol IN LISTS _lmflow_exports)
    file(APPEND "${_def}" "  ${_symbol}\n")
  endforeach()
  target_sources(${target} PRIVATE "${_def}")
endfunction()

if(LMFLOW_BUILD_KERNELS)
  file(GLOB _lmflow_kernel_sources CONFIGURE_DEPENDS
       "${LMFLOW_SRC}/cpp/kernels/*.cc")
  if(LMFLOW_BUILD_OPENCV_ADAPTER)
    # Image I/O kernels are optional: keep OpenCV out of the default kernel archive.
    find_package(OpenCV REQUIRED COMPONENTS core imgcodecs)
    file(GLOB _lmflow_opencv_kernel_sources CONFIGURE_DEPENDS
         "${LMFLOW_SRC}/cpp/kernels/opencv/*.cc")
    list(APPEND _lmflow_kernel_sources ${_lmflow_opencv_kernel_sources})
  endif()
  add_library(lmflow_kernels_archive STATIC
    ${_lmflow_kernel_sources}
    "${LMFLOW_SRC}/cpp/abi_assert.cc")
  set_target_properties(lmflow_kernels_archive PROPERTIES
    OUTPUT_NAME lmflow_kernels
    POSITION_INDEPENDENT_CODE ON)
  target_include_directories(lmflow_kernels_archive PUBLIC
    "$<BUILD_INTERFACE:${LMFLOW_SRC}/include>"
    "$<INSTALL_INTERFACE:include>")
  target_link_libraries(lmflow_kernels_archive PUBLIC lmflow_core_static)
  if(LMFLOW_BUILD_OPENCV_ADAPTER)
    target_include_directories(lmflow_kernels_archive PRIVATE
      "${LMFLOW_SRC}/adapters/opencv/include"
      ${OpenCV_INCLUDE_DIRS})
    # Static consumers must resolve codec symbols pulled in by the image kernels.
    target_link_libraries(lmflow_kernels_archive PUBLIC ${OpenCV_LIBS})
  endif()
  add_dependencies(lmflow_kernels_archive flow_engine)

  add_library(lmflow_kernels INTERFACE)
  _lmflow_interface_whole_archive(lmflow_kernels lmflow_kernels_archive)
  target_include_directories(lmflow_kernels INTERFACE
    "$<BUILD_INTERFACE:${LMFLOW_SRC}/include>"
    "$<INSTALL_INTERFACE:include>")
  add_library(lmflow::kernels ALIAS lmflow_kernels)
endif()

if(LMFLOW_BUILD_SHARED_LIBS)
  add_library(lmflow_core_shared SHARED "${LMFLOW_ROOT}/cmake/lmflow_link.cc")
  set_target_properties(lmflow_core_shared PROPERTIES
    OUTPUT_NAME lmflow_core)
  target_include_directories(lmflow_core_shared PUBLIC
    "$<BUILD_INTERFACE:${LMFLOW_SRC}/include>"
    "$<INSTALL_INTERFACE:include>")
  add_dependencies(lmflow_core_shared flow_engine)
  _lmflow_whole_archive(lmflow_core_shared lmflow_core_static)
  _lmflow_add_windows_exports(lmflow_core_shared)
  add_library(lmflow::core ALIAS lmflow_core_shared)

  add_library(lmflow_complete SHARED "${LMFLOW_ROOT}/cmake/lmflow_link.cc")
  set_target_properties(lmflow_complete PROPERTIES
    OUTPUT_NAME lmflow)
  target_include_directories(lmflow_complete PUBLIC
    "$<BUILD_INTERFACE:${LMFLOW_SRC}/include>"
    "$<INSTALL_INTERFACE:include>")
  add_dependencies(lmflow_complete flow_engine)
  if(LMFLOW_BUILD_KERNELS)
    _lmflow_whole_archive(lmflow_complete lmflow_core_static lmflow_kernels_archive)
  else()
    _lmflow_whole_archive(lmflow_complete lmflow_core_static)
  endif()
  _lmflow_add_windows_exports(lmflow_complete)
else()
  add_library(lmflow_core INTERFACE)
  target_link_libraries(lmflow_core INTERFACE lmflow_core_static)
  add_library(lmflow::core ALIAS lmflow_core)

  add_library(lmflow_complete INTERFACE)
  if(LMFLOW_BUILD_KERNELS)
    target_link_libraries(lmflow_complete INTERFACE lmflow_kernels)
  endif()
  target_link_libraries(lmflow_complete INTERFACE lmflow_core_static)
endif()

add_library(lmflow::lmflow ALIAS lmflow_complete)

if(LMFLOW_BUILD_CLI)
  # The CLI is a separate crate with its own target directory: linking the bundled
  # kernel archive changes its Rust link inputs and must not affect the pure core.
  set(_lmflow_cli_target_dir "${LMFLOW_SRC}/cli/target")
  if(LMFLOW_RUST_TARGET)
    set(_lmflow_cli_profile_dir "${_lmflow_cli_target_dir}/${LMFLOW_RUST_TARGET}")
  else()
    set(_lmflow_cli_profile_dir "${_lmflow_cli_target_dir}")
  endif()
  set(_lmflow_cli_binary
      "${_lmflow_cli_profile_dir}/$<IF:${_lmflow_optimized},release,debug>/lmflow${CMAKE_EXECUTABLE_SUFFIX}")
  set(_lmflow_cli_env "CARGO_TARGET_DIR=${_lmflow_cli_target_dir}")
  set(_lmflow_cli_depends)
  if(LMFLOW_BUILD_KERNELS)
    list(APPEND _lmflow_cli_env
         "LMFLOW_KERNELS_ARCHIVE=$<TARGET_FILE:lmflow_kernels_archive>")
    if(NOT MSVC)
      if(APPLE)
        set(_lmflow_cli_cxx_runtime c++)
      else()
        set(_lmflow_cli_cxx_runtime stdc++)
      endif()
      list(APPEND _lmflow_cli_env "LMFLOW_CXX_RUNTIME=${_lmflow_cli_cxx_runtime}")
    endif()
    if(LMFLOW_BUILD_OPENCV_ADAPTER)
      # Cargo bypasses CMake targets, so forward the native libraries and their
      # linker search directories explicitly. Use a delimiter that is not special
      # to CMake lists or shell command lines.
      set(_lmflow_cli_native_libs)
      set(_lmflow_cli_native_search)
      foreach(_opencv_lib IN LISTS OpenCV_LIBS)
        if(TARGET "${_opencv_lib}")
          get_target_property(_opencv_lib_type "${_opencv_lib}" TYPE)
          if(_opencv_lib_type STREQUAL "STATIC_LIBRARY")
            set(_opencv_link_kind static)
          else()
            set(_opencv_link_kind dylib)
          endif()
          list(APPEND _lmflow_cli_native_libs
               "${_opencv_link_kind}=${_opencv_lib}")
          list(APPEND _lmflow_cli_native_search
               "$<TARGET_LINKER_FILE_DIR:${_opencv_lib}>")
        elseif(IS_ABSOLUTE "${_opencv_lib}")
          get_filename_component(_opencv_lib_dir "${_opencv_lib}" DIRECTORY)
          get_filename_component(_opencv_lib_name "${_opencv_lib}" NAME)
          if(_opencv_lib_name MATCHES "\\.a$")
            set(_opencv_link_kind static)
          else()
            set(_opencv_link_kind dylib)
          endif()
          string(REGEX REPLACE "^lib" "" _opencv_lib_name "${_opencv_lib_name}")
          string(REGEX REPLACE "\\.(so|dylib|a|lib)(\\..*)?$" ""
                 _opencv_lib_name "${_opencv_lib_name}")
          # macOS libraries may use names such as libopencv_core.4.6.dylib.
          string(REGEX REPLACE "\\.[0-9].*$" "" _opencv_lib_name "${_opencv_lib_name}")
          list(APPEND _lmflow_cli_native_libs
               "${_opencv_link_kind}=${_opencv_lib_name}")
          list(APPEND _lmflow_cli_native_search "${_opencv_lib_dir}")
        elseif(_opencv_lib MATCHES "^-l(.+)$")
          list(APPEND _lmflow_cli_native_libs "dylib=${CMAKE_MATCH_1}")
        else()
          message(FATAL_ERROR
                  "Unsupported OpenCV_LIBS entry for CLI linking: ${_opencv_lib}")
        endif()
      endforeach()
      list(REMOVE_DUPLICATES _lmflow_cli_native_libs)
      list(REMOVE_DUPLICATES _lmflow_cli_native_search)
      list(JOIN _lmflow_cli_native_libs "|" _lmflow_cli_native_libs_env)
      list(JOIN _lmflow_cli_native_search "|" _lmflow_cli_native_search_env)
      list(APPEND _lmflow_cli_env
           "LMFLOW_NATIVE_LINK_LIBS=${_lmflow_cli_native_libs_env}")
      list(APPEND _lmflow_cli_env
           "LMFLOW_NATIVE_LINK_SEARCH=${_lmflow_cli_native_search_env}")
    endif()
    list(APPEND _lmflow_cli_depends lmflow_kernels_archive)
  endif()

  add_custom_target(lmflow_cli ALL
    BYPRODUCTS "${_lmflow_cli_binary}"
    COMMAND ${CMAKE_COMMAND} -E env ${_lmflow_cli_env}
            ${CARGO} build "$<${_lmflow_optimized}:--release>"
            ${_lmflow_rust_target_args} --bin lmflow
    WORKING_DIRECTORY "${LMFLOW_SRC}/cli"
    DEPENDS ${_lmflow_cli_depends}
    COMMENT "cargo build ($<IF:${_lmflow_optimized},release,dev> profile) — lmflow CLI"
    COMMAND_EXPAND_LISTS VERBATIM USES_TERMINAL)
endif()
