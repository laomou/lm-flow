#ifndef LMFLOW_FFMPEG_RUNTIME_NO_ALIASES
#define LMFLOW_FFMPEG_RUNTIME_NO_ALIASES
#endif
#include "ffmpeg_runtime.hpp"

#include <dlfcn.h>

#include <cstdlib>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

namespace lmflow::ffmpeg_runtime {
namespace {

struct LibrarySpec {
  const char* stem;
  const char* version_symbol;
  int expected_major;
};

constexpr LibrarySpec kLibraries[] = {
    {"libavutil", "avutil_version", LIBAVUTIL_VERSION_MAJOR},
    {"libswresample", "swresample_version", LIBSWRESAMPLE_VERSION_MAJOR},
    {"libswscale", "swscale_version", LIBSWSCALE_VERSION_MAJOR},
    {"libavcodec", "avcodec_version", LIBAVCODEC_VERSION_MAJOR},
    {"libavformat", "avformat_version", LIBAVFORMAT_VERSION_MAJOR},
    {"libavdevice", "avdevice_version", LIBAVDEVICE_VERSION_MAJOR},
};
constexpr size_t kLibraryCount = sizeof(kLibraries) / sizeof(kLibraries[0]);

std::mutex g_mutex;
bool g_loaded = false;
void* g_handles[kLibraryCount] = {};
thread_local std::string tls_error;

std::string LibraryName(const LibrarySpec& spec) {
#if defined(__APPLE__)
  return std::string(spec.stem) + "." +
         std::to_string(spec.expected_major) + ".dylib";
#else
  return std::string(spec.stem) + ".so." +
         std::to_string(spec.expected_major);
#endif
}

std::vector<std::string> SearchDirectories() {
  std::vector<std::string> dirs;
  if (const char* env = std::getenv("LMFLOW_FFMPEG_LIBRARY_DIR")) {
    std::istringstream stream(env);
    std::string item;
    while (std::getline(stream, item, ':')) {
      if (!item.empty()) dirs.push_back(item);
    }
  }
  const char* common_dirs[] = {
      "/usr/local/lib",
      "/usr/lib",
      "/usr/lib/x86_64-linux-gnu",
      "/lib/x86_64-linux-gnu",
      "/usr/lib/aarch64-linux-gnu",
      "/lib/aarch64-linux-gnu",
      "/opt/homebrew/lib",
      "/opt/homebrew/opt/ffmpeg/lib",
      "/usr/local/opt/ffmpeg/lib",
      "/opt/local/lib",
  };
  for (const char* dir : common_dirs) dirs.emplace_back(dir);
  return dirs;
}

void* OpenLibrary(const LibrarySpec& spec, std::string* attempted) {
  const std::string name = LibraryName(spec);
  for (const auto& dir : SearchDirectories()) {
    const std::string path = dir + "/" + name;
    dlerror();
    if (void* handle = dlopen(path.c_str(), RTLD_NOW | RTLD_GLOBAL)) {
      return handle;
    }
    if (attempted) {
      *attempted += path;
      if (const char* error = dlerror()) {
        *attempted += " (";
        *attempted += error;
        *attempted += ")";
      }
      *attempted += "; ";
    }
  }
  dlerror();
  void* handle = dlopen(name.c_str(), RTLD_NOW | RTLD_GLOBAL);
  if (attempted) {
    *attempted += name;
    if (const char* error = dlerror()) {
      *attempted += " (";
      *attempted += error;
      *attempted += ")";
    }
  }
  return handle;
}

template <typename Function>
bool ResolveSymbol(void* handle, const char* name, Function* target,
                   std::string* error) {
  dlerror();
  void* symbol = dlsym(handle, name);
  const char* dl_error = dlerror();
  if (dl_error || symbol == nullptr) {
    *error = std::string("required symbol '") + name + "' is unavailable";
    if (dl_error) {
      *error += ": ";
      *error += dl_error;
    }
    return false;
  }
  *target = reinterpret_cast<Function>(symbol);
  return true;
}

void CloseLibraries() {
  for (size_t i = kLibraryCount; i > 0; --i) {
    if (g_handles[i - 1] != nullptr) {
      dlclose(g_handles[i - 1]);
      g_handles[i - 1] = nullptr;
    }
  }
}

bool LoadLocked() {
  tls_error.clear();
  for (size_t i = 0; i < kLibraryCount; ++i) {
    const LibrarySpec& spec = kLibraries[i];
    std::string attempted;
    void* handle = OpenLibrary(spec, &attempted);
    if (handle == nullptr) {
      tls_error = "FFmpeg runtime library " + LibraryName(spec) +
                  " could not be loaded; tried: " + attempted;
      return false;
    }
    g_handles[i] = handle;

#define LMFLOW_FFMPEG_RUNTIME_RESOLVE(name)                    \
  if (!ResolveSymbol(handle, #name, &name, &tls_error)) {       \
    tls_error = LibraryName(spec) + ": " + tls_error;     \
    return false;                                              \
  }

    switch (i) {
      case 0:
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(av_channel_layout_copy)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(av_channel_layout_compare)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(av_channel_layout_default)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(av_channel_layout_uninit)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(av_dict_free)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(av_frame_alloc)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(av_frame_free)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(av_frame_get_buffer)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(av_frame_make_writable)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(av_free)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(av_freep)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(av_get_bytes_per_sample)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(av_malloc)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(av_opt_set)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(av_rescale_q)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(av_rescale_q_rnd)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(av_rescale_rnd)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(av_sample_fmt_is_planar)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(av_samples_set_silence)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(av_strerror)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(avutil_version)
        break;
      case 1:
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(swr_alloc_set_opts2)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(swr_convert)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(swr_free)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(swr_get_delay)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(swr_init)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(swresample_version)
        break;
      case 2:
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(sws_freeContext)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(sws_getContext)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(sws_scale)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(swscale_version)
        break;
      case 3:
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(av_packet_alloc)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(av_packet_free)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(av_packet_rescale_ts)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(av_packet_unref)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(avcodec_alloc_context3)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(avcodec_find_decoder)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(avcodec_find_encoder)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(avcodec_find_encoder_by_name)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(avcodec_free_context)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(avcodec_open2)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(avcodec_parameters_copy)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(avcodec_parameters_from_context)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(avcodec_parameters_to_context)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(avcodec_receive_frame)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(avcodec_receive_packet)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(avcodec_send_frame)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(avcodec_send_packet)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(avcodec_version)
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(61, 13, 100)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(avcodec_get_supported_config)
#endif
        break;
      case 4:
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(avio_alloc_context)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(avio_context_free)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(avio_flush)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(av_find_best_stream)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(av_find_input_format)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(av_interleaved_write_frame)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(av_read_frame)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(av_write_trailer)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(avformat_alloc_context)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(avformat_alloc_output_context2)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(avformat_close_input)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(avformat_find_stream_info)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(avformat_free_context)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(avformat_new_stream)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(avformat_open_input)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(avformat_write_header)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(avformat_version)
        break;
      case 5:
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(avdevice_register_all)
        LMFLOW_FFMPEG_RUNTIME_RESOLVE(avdevice_version)
        break;
    }
#undef LMFLOW_FFMPEG_RUNTIME_RESOLVE

    using VersionFunction = unsigned (*)();
    VersionFunction version = nullptr;
    if (!ResolveSymbol(handle, spec.version_symbol,
                       reinterpret_cast<VersionFunction*>(&version),
                       &tls_error)) {
      tls_error = LibraryName(spec) + ": " + tls_error;
      return false;
    }
    const unsigned found_major = version() >> 16;
    if (found_major != static_cast<unsigned>(spec.expected_major)) {
      tls_error = LibraryName(spec) + " reports FFmpeg major " +
                  std::to_string(found_major) + ", but this kernel plugin was " +
                  "built for FFmpeg " +
                  std::to_string(LIBAVCODEC_VERSION_MAJOR) + ".x (major " +
                  std::to_string(spec.expected_major) + ")";
      return false;
    }
  }
  return true;
}

}  // namespace

bool Load() {
  std::lock_guard<std::mutex> lock(g_mutex);
  if (g_loaded) return true;
  if (!LoadLocked()) {
    CloseLibraries();
    return false;
  }
  g_loaded = true;
  return true;
}

const char* LastError() { return tls_error.c_str(); }

}  // namespace lmflow::ffmpeg_runtime
