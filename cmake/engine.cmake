# Cargo builds the pure Rust static core. CMake builds the optional C++ kernels
# and exposes static/shared variants selected by LMFLOW_BUILD_SHARED_LIBS.

set(_lmflow_optimized "$<OR:$<CONFIG:Release>,$<CONFIG:RelWithDebInfo>,$<CONFIG:MinSizeRel>>")

if((LMFLOW_BUILD_FFMPEG_KERNELS OR LMFLOW_BUILD_FFMPEG_PLUGINS) AND NOT LMFLOW_BUILD_KERNELS)
  message(FATAL_ERROR "LMFLOW_BUILD_FFMPEG_KERNELS and LMFLOW_BUILD_FFMPEG_PLUGINS require LMFLOW_BUILD_KERNELS=ON")
endif()
if(LMFLOW_BUILD_KERNEL_PLUGINS AND NOT LMFLOW_BUILD_KERNELS)
  message(FATAL_ERROR "LMFLOW_BUILD_KERNEL_PLUGINS requires LMFLOW_BUILD_KERNELS=ON")
endif()
if(LMFLOW_BUILD_KERNEL_PLUGINS AND NOT LMFLOW_BUILD_CLI)
  message(FATAL_ERROR "LMFLOW_BUILD_KERNEL_PLUGINS requires LMFLOW_BUILD_CLI=ON")
endif()
if(LMFLOW_BUILD_FFMPEG_KERNELS AND LMFLOW_BUILD_FFMPEG_PLUGINS)
  message(FATAL_ERROR "LMFLOW_BUILD_FFMPEG_KERNELS and LMFLOW_BUILD_FFMPEG_PLUGINS are mutually exclusive")
endif()
if(LMFLOW_BUILD_FFMPEG_KERNELS AND LMFLOW_BUILD_KERNEL_PLUGINS)
  message(FATAL_ERROR "LMFLOW_BUILD_FFMPEG_KERNELS requires LMFLOW_BUILD_KERNEL_PLUGINS=OFF")
endif()
if(LMFLOW_BUILD_FFMPEG_PLUGINS AND NOT LMFLOW_BUILD_KERNEL_PLUGINS)
  message(FATAL_ERROR "LMFLOW_BUILD_FFMPEG_PLUGINS requires LMFLOW_BUILD_KERNEL_PLUGINS=ON")
endif()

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
       "${LMFLOW_SRC}/cpp/kernels/*.cc"
       "${LMFLOW_SRC}/cpp/kernels/cv/*.cc")
  set(_lmflow_base_kernel_sources ${_lmflow_kernel_sources})
  if(LMFLOW_BUILD_FFMPEG_KERNELS OR LMFLOW_BUILD_FFMPEG_PLUGINS)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET
      libavformat>=59 libavcodec>=59 libavutil>=57 libavdevice>=59
      libswresample>=4 libswscale>=5)
  endif()
  if(LMFLOW_BUILD_FFMPEG_KERNELS)
    file(GLOB _lmflow_ffmpeg_sources CONFIGURE_DEPENDS
         "${LMFLOW_SRC}/cpp/kernels/audio/*.cc"
         "${LMFLOW_SRC}/cpp/kernels/video/*.cc")
    list(APPEND _lmflow_kernel_sources ${_lmflow_ffmpeg_sources})
  endif()
  add_library(lmflow_kernels_archive STATIC ${_lmflow_kernel_sources})
  set_target_properties(lmflow_kernels_archive PROPERTIES
    OUTPUT_NAME lmflow_kernels
    POSITION_INDEPENDENT_CODE ON)
  target_include_directories(lmflow_kernels_archive
    PUBLIC
      "$<BUILD_INTERFACE:${LMFLOW_SRC}/include>"
      "$<INSTALL_INTERFACE:include>"
    PRIVATE
      "${LMFLOW_ROOT}/third_party/stb"
      "${LMFLOW_SRC}/cpp/kernels")
  if(LMFLOW_BUILD_FFMPEG_KERNELS)
    target_link_libraries(lmflow_kernels_archive PUBLIC PkgConfig::FFMPEG)
  endif()
  target_link_libraries(lmflow_kernels_archive PUBLIC lmflow_core_static)
  add_dependencies(lmflow_kernels_archive flow_engine)

  # Keep the ABI/macro assertions under compilation without registering
  # AbiProbeKernel in the default runtime registry.
  add_library(lmflow_abi_assert OBJECT "${LMFLOW_SRC}/cpp/abi_assert.cc")
  target_include_directories(lmflow_abi_assert PRIVATE "${LMFLOW_SRC}/include")
  add_dependencies(lmflow_abi_assert flow_engine)
  add_dependencies(lmflow_kernels_archive lmflow_abi_assert)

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
  set(_lmflow_cli_ffmpeg_env)
  if(WIN32)
    # Plugins built on Windows import the host C ABI from lmflow.exe.
    set(_lmflow_cli_import_lib
        "${_lmflow_cli_profile_dir}/$<IF:${_lmflow_optimized},release,debug>/lmflow_cli.lib")
    list(APPEND _lmflow_cli_env "LMFLOW_CLI_IMPORT_LIB=${_lmflow_cli_import_lib}")
  endif()
  set(_lmflow_cli_depends)
  if(LMFLOW_BUILD_KERNELS AND NOT LMFLOW_BUILD_KERNEL_PLUGINS)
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
    if(LMFLOW_BUILD_FFMPEG_KERNELS)
      set(_lmflow_ffmpeg_libs "${FFMPEG_LIBRARIES}")
      set(_lmflow_ffmpeg_search "${FFMPEG_LIBRARY_DIRS}")
      # Pass path lists through files rather than environment values so Windows
      # install paths such as "C:/Program Files/ffmpeg/lib/avcodec.lib" keep
      # their spaces without breaking generated Makefiles.
      string(REPLACE ";" "\n" _lmflow_ffmpeg_libs "${_lmflow_ffmpeg_libs}")
      string(REPLACE ";" "\n" _lmflow_ffmpeg_search "${_lmflow_ffmpeg_search}")
      set(_lmflow_ffmpeg_libs_file
          "${CMAKE_CURRENT_BINARY_DIR}/lmflow_ffmpeg_libs.txt")
      set(_lmflow_ffmpeg_search_file
          "${CMAKE_CURRENT_BINARY_DIR}/lmflow_ffmpeg_search.txt")
      file(GENERATE OUTPUT "${_lmflow_ffmpeg_libs_file}"
           CONTENT "${_lmflow_ffmpeg_libs}\n")
      file(GENERATE OUTPUT "${_lmflow_ffmpeg_search_file}"
           CONTENT "${_lmflow_ffmpeg_search}\n")
      list(APPEND _lmflow_cli_ffmpeg_env
        "LMFLOW_FFMPEG_LIBS_FILE=${_lmflow_ffmpeg_libs_file}"
        "LMFLOW_FFMPEG_SEARCH_FILE=${_lmflow_ffmpeg_search_file}")
    endif()
    list(APPEND _lmflow_cli_depends lmflow_kernels_archive)
  endif()

  add_custom_target(lmflow_cli ALL
    BYPRODUCTS "${_lmflow_cli_binary}"
    COMMAND ${CMAKE_COMMAND} -E env ${_lmflow_cli_env} ${_lmflow_cli_ffmpeg_env}
            ${CARGO} build "$<${_lmflow_optimized}:--release>"
            ${_lmflow_rust_target_args} --bin lmflow
    WORKING_DIRECTORY "${LMFLOW_SRC}/cli"
    DEPENDS ${_lmflow_cli_depends}
    COMMENT "cargo build ($<IF:${_lmflow_optimized},release,dev> profile) — lmflow CLI"
    COMMAND_EXPAND_LISTS VERBATIM USES_TERMINAL)
endif()
if(LMFLOW_BUILD_KERNEL_PLUGINS)
  # Compile the existing kernel implementations with deferred registration. The
  # plugin resolves lmflow_* from the host executable instead of linking a second
  # copy of the engine. Build-tree output sits beside the CLI so its default
  # executable-adjacent kernels/ discovery works without environment setup.
  function(_lmflow_add_kernel_plugin target entry use_ffmpeg)
    add_library(${target} MODULE "${entry}" ${ARGN})
    # The output directory is shared with the separately built CLI and may have
    # been removed by a clean or by switching build modes. Recreate it before
    # linking so plugin builds are self-contained.
    add_custom_command(TARGET ${target} PRE_LINK
      COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:${target}>"
      VERBATIM)
    set_target_properties(${target} PROPERTIES
      OUTPUT_NAME "${target}"
      PREFIX "lib"
      POSITION_INDEPENDENT_CODE ON
      LIBRARY_OUTPUT_DIRECTORY
        "${_lmflow_cli_profile_dir}/$<IF:${_lmflow_optimized},release,debug>/kernels"
      RUNTIME_OUTPUT_DIRECTORY
        "${_lmflow_cli_profile_dir}/$<IF:${_lmflow_optimized},release,debug>/kernels")
    target_compile_features(${target} PRIVATE cxx_std_17)
    target_compile_definitions(${target} PRIVATE LMFLOW_KERNEL_PLUGIN=1)
    target_include_directories(${target} PRIVATE
      "${LMFLOW_SRC}/include" "${LMFLOW_SRC}/cpp/kernels"
      "${LMFLOW_ROOT}/third_party/stb")
    if(use_ffmpeg)
      target_link_libraries(${target} PRIVATE PkgConfig::FFMPEG)
    endif()
    add_dependencies(${target} lmflow_cli)
    if(WIN32)
      target_link_libraries(${target} PRIVATE "${_lmflow_cli_import_lib}")
    elseif(APPLE)
      target_link_options(${target} PRIVATE "-Wl,-undefined,dynamic_lookup")
      set_property(TARGET ${target} APPEND PROPERTY SUFFIX ".dylib")
    elseif(use_ffmpeg AND FFMPEG_LIBRARY_DIRS)
      set_target_properties(${target} PROPERTIES
        INSTALL_RPATH "${FFMPEG_LIBRARY_DIRS}")
    endif()
  endfunction()

  _lmflow_add_kernel_plugin(lmflow_cpp_plugin
    "${LMFLOW_SRC}/cpp/plugins/bundled.cc" FALSE
    ${_lmflow_base_kernel_sources})

  if(LMFLOW_BUILD_FFMPEG_PLUGINS)
    file(GLOB _lmflow_audio_plugin_sources CONFIGURE_DEPENDS
         "${LMFLOW_SRC}/cpp/kernels/audio/*.cc")
    file(GLOB _lmflow_video_plugin_sources CONFIGURE_DEPENDS
         "${LMFLOW_SRC}/cpp/kernels/video/*.cc")
    _lmflow_add_kernel_plugin(lmflow_audio_plugin
      "${LMFLOW_SRC}/cpp/plugins/ffmpeg_audio.cc" TRUE
      ${_lmflow_audio_plugin_sources})
    _lmflow_add_kernel_plugin(lmflow_video_plugin
      "${LMFLOW_SRC}/cpp/plugins/ffmpeg_video.cc" TRUE
      ${_lmflow_video_plugin_sources})
  endif()
endif()
