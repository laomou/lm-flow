cmake_minimum_required(VERSION 3.18)

function(_run_cli output)
  execute_process(
    COMMAND "${cli}" ${ARGN}
    WORKING_DIRECTORY "${TEST_DIR}/cwd"
    RESULT_VARIABLE _status
    OUTPUT_VARIABLE _stdout
    ERROR_VARIABLE _stderr)
  if(NOT _status EQUAL 0)
    message(FATAL_ERROR "lmflow ${ARGN} failed (${_status}):\n${_stdout}\n${_stderr}")
  endif()
  set(${output} "${_stdout}" PARENT_SCOPE)
endfunction()

function(_expect_media_kernels json)
  string(REGEX MATCHALL "\"name\":\"(Audio|Video|MediaMux)[^\"]*\"" _names "${json}")
  list(LENGTH _names _count)
  if(NOT _count EQUAL 11)
    message(FATAL_ERROR "expected 11 media kernels, got ${_count}: ${json}")
  endif()
  foreach(_kernel IN ITEMS
      AudioCapture AudioFileRead AudioFileWrite AudioDecode AudioEncode
      VideoCapture VideoFileRead VideoFileWrite VideoDecode VideoEncode MediaMux)
    if(NOT json MATCHES "\"name\":\"${_kernel}\"")
      message(FATAL_ERROR "missing plugin kernel ${_kernel}: ${json}")
    endif()
  endforeach()
endfunction()

file(REMOVE_RECURSE "${TEST_DIR}")
file(MAKE_DIRECTORY "${TEST_DIR}/base/bin" "${TEST_DIR}/explicit/bin"
                    "${TEST_DIR}/explicit/kernels" "${TEST_DIR}/cwd")
configure_file("${CLI}" "${TEST_DIR}/base/bin/${CLI_NAME}" COPYONLY)
configure_file("${CLI}" "${TEST_DIR}/explicit/bin/${CLI_NAME}" COPYONLY)

# The base CLI has no statically linked FFmpeg operators.
set(_saved_kernel_path "$ENV{LMFLOW_KERNEL_PATH}")
unset(ENV{LMFLOW_KERNEL_PATH})
set(cli "${TEST_DIR}/base/bin/${CLI_NAME}")
_run_cli(_base kernels --json)
if(_base MATCHES "\"name\":\"(Audio|Video)")
  message(FATAL_ERROR "base CLI unexpectedly contains FFmpeg kernels: ${_base}")
endif()

# Default executable-adjacent discovery loads both plugin libraries.
file(MAKE_DIRECTORY "${TEST_DIR}/base/bin/kernels")
configure_file("${AUDIO_PLUGIN}" "${TEST_DIR}/base/bin/kernels/" COPYONLY)
configure_file("${VIDEO_PLUGIN}" "${TEST_DIR}/base/bin/kernels/" COPYONLY)
_run_cli(_loaded kernels --json)
_expect_media_kernels("${_loaded}")

# LMFLOW_KERNEL_PATH works without an adjacent kernels directory.
configure_file("${AUDIO_PLUGIN}" "${TEST_DIR}/explicit/kernels/" COPYONLY)
configure_file("${VIDEO_PLUGIN}" "${TEST_DIR}/explicit/kernels/" COPYONLY)
set(ENV{LMFLOW_KERNEL_PATH} "${TEST_DIR}/explicit/kernels")
set(cli "${TEST_DIR}/explicit/bin/${CLI_NAME}")
_run_cli(_env_loaded kernels --json)
_expect_media_kernels("${_env_loaded}")
unset(ENV{LMFLOW_KERNEL_PATH})
set(cli "${TEST_DIR}/base/bin/${CLI_NAME}")

file(TO_CMAKE_PATH "${WAV}" _wav)
file(TO_CMAKE_PATH "${TEST_DIR}/output.mp3" _mp3)
file(TO_CMAKE_PATH "${TEST_DIR}/roundtrip.wav" _roundtrip)
file(WRITE "${TEST_DIR}/wav-to-mp3.yaml"
  "nodes:\n"
  "  - name: read\n    kernel: AudioFileRead\n    output_ports: [data]\n    options: { path: \"${_wav}\" }\n"
  "  - name: decode\n    kernel: AudioDecode\n    input_ports: [data]\n    output_ports: [pcm]\n    options: { format: wav }\n"
  "  - name: encode\n    kernel: AudioEncode\n    input_ports: [pcm]\n    output_ports: [encoded]\n    options: { format: mp3 }\n"
  "  - name: write\n    kernel: AudioFileWrite\n    input_ports: [encoded]\n    options: { path: \"${_mp3}\" }\n")
_run_cli(_run run "${TEST_DIR}/wav-to-mp3.yaml" --json)
if(NOT _run MATCHES "\"ok\":true" OR NOT _run MATCHES "\"audio.frames_encoded\":[1-9]")
  message(FATAL_ERROR "plugin audio graph did not encode MP3: ${_run}")
endif()
file(READ "${TEST_DIR}/output.mp3" _mp3_hex HEX LIMIT 6)
if(NOT _mp3_hex MATCHES "^(494433|ff[0-9a-f][0-9a-f])")
  message(FATAL_ERROR "AudioEncode plugin did not produce MP3 bytes: ${_mp3_hex}")
endif()

file(WRITE "${TEST_DIR}/mp3-to-wav.yaml"
  "nodes:\n"
  "  - name: read\n    kernel: AudioFileRead\n    output_ports: [data]\n    options: { path: \"${_mp3}\" }\n"
  "  - name: decode\n    kernel: AudioDecode\n    input_ports: [data]\n    output_ports: [pcm]\n    options: { format: mp3 }\n"
  "  - name: encode\n    kernel: AudioEncode\n    input_ports: [pcm]\n    output_ports: [encoded]\n    options: { format: wav }\n"
  "  - name: write\n    kernel: AudioFileWrite\n    input_ports: [encoded]\n    options: { path: \"${_roundtrip}\" }\n")
_run_cli(_roundtrip run "${TEST_DIR}/mp3-to-wav.yaml" --json)
if(NOT _roundtrip MATCHES "\"ok\":true")
  message(FATAL_ERROR "plugin audio round-trip failed: ${_roundtrip}")
endif()
file(READ "${TEST_DIR}/roundtrip.wav" _wav_hex HEX LIMIT 12)
if(NOT _wav_hex MATCHES "^52494646........57415645$")
  message(FATAL_ERROR "AudioEncode plugin did not produce WAV bytes: ${_wav_hex}")
endif()

if(EXISTS "${H264}")
  file(TO_CMAKE_PATH "${H264}" _h264)
  file(TO_CMAKE_PATH "${TEST_DIR}/output-h265.mp4" _h265)
  file(WRITE "${TEST_DIR}/h264-to-h265.yaml"
    "nodes:\n"
    "  - name: read\n    kernel: VideoFileRead\n    output_ports: [input_bytes]\n    options: { path: \"${_h264}\" }\n"
    "  - name: decode\n    kernel: VideoDecode\n    input_ports: [input_bytes]\n    output_ports: [rgb]\n    options: { format: h264 }\n"
    "  - name: encode\n    kernel: VideoEncode\n    input_ports: [rgb]\n    output_ports: [output_bytes]\n    options: { format: h265 }\n"
    "  - name: write\n    kernel: VideoFileWrite\n    input_ports: [output_bytes]\n    options: { path: \"${_h265}\" }\n")
  _run_cli(_video run "${TEST_DIR}/h264-to-h265.yaml" --json)
  if(NOT _video MATCHES "\"ok\":true" OR NOT _video MATCHES "\"video.frames_encoded\":[1-9]")
    message(FATAL_ERROR "plugin video graph did not encode H.265: ${_video}")
  endif()
  file(READ "${TEST_DIR}/output-h265.mp4" _mp4_hex HEX LIMIT 12)
  if(NOT _mp4_hex MATCHES "^........66747970")
    message(FATAL_ERROR "VideoEncode plugin did not produce MP4 bytes: ${_mp4_hex}")
  endif()

  file(TO_CMAKE_PATH "${TEST_DIR}/muxed.mp4" _muxed)
  file(WRITE "${TEST_DIR}/media-mux.yaml"
    "nodes:\n"
    "  - name: video\n    kernel: VideoFileRead\n    output_ports: [video_bytes]\n    options: { path: \"${_h264}\" }\n"
    "  - name: audio\n    kernel: AudioFileRead\n    output_ports: [audio_bytes]\n    options: { path: \"${_mp3}\" }\n"
    "  - name: mux\n    kernel: MediaMux\n    input_ports: [video_bytes, audio_bytes]\n    output_ports: [output_bytes]\n    options: { format: mp4 }\n"
    "  - name: write\n    kernel: VideoFileWrite\n    input_ports: [output_bytes]\n    options: { path: \"${_muxed}\" }\n")
  _run_cli(_mux run "${TEST_DIR}/media-mux.yaml" --json)
  if(NOT _mux MATCHES "\"ok\":true" OR NOT _mux MATCHES "\"media.packets_muxed\":[1-9]")
    message(FATAL_ERROR "plugin MediaMux graph failed: ${_mux}")
  endif()
  file(READ "${TEST_DIR}/muxed.mp4" _muxed_hex HEX LIMIT 12)
  if(NOT _muxed_hex MATCHES "^........66747970")
    message(FATAL_ERROR "MediaMux plugin did not produce MP4 bytes: ${_muxed_hex}")
  endif()
endif()

message(STATUS "ffmpeg_plugin_cli_test: plugin discovery and media round-trips passed")
