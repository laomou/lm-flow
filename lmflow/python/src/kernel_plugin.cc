#include "kernel_plugin.h"

#include "lmflow/plugin.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#include <cstdint>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>

namespace lmflow {
namespace {

struct PluginSpec {
  const char* filename;
  bool optional;
};

#if defined(_WIN32)
constexpr PluginSpec kPlugins[] = {
    {"lmflow_cpp_plugin.dll", false},
};
#elif defined(__APPLE__)
constexpr PluginSpec kPlugins[] = {
    {"liblmflow_cpp_plugin.dylib", false},
    {"liblmflow_ffmpeg_audio_plugin.dylib", true},
    {"liblmflow_ffmpeg_video_plugin.dylib", true},
};
#else
constexpr PluginSpec kPlugins[] = {
    {"liblmflow_cpp_plugin.so", false},
    {"liblmflow_ffmpeg_audio_plugin.so", true},
    {"liblmflow_ffmpeg_video_plugin.so", true},
};
#endif
constexpr size_t kPluginCount = sizeof(kPlugins) / sizeof(kPlugins[0]);

std::mutex g_mutex;
bool g_attempted = false;
bool g_base_loaded = false;
bool g_plugin_loaded[kPluginCount] = {};
void* g_plugin_handles[kPluginCount] = {};
std::string g_base_error;
std::string g_ffmpeg_error;
thread_local std::string tls_plugin_error;

LMFlowStatus RegisterKernelCallback(const char* name,
                                    const LMFlowKernelVTable* vt,
                                    void* factory,
                                    LMFlowKernelLanguage language) {
  return lmflow_register_kernel_with_language(name, vt, factory, language);
}

LMFlowStatus RegisterTypeCallback(uint64_t type_id, const char* name,
                                  size_t size, size_t align) {
  return lmflow_register_type_descriptor(type_id, name, size, align);
}

void SetErrorCallback(const char* message) {
  tls_plugin_error = message == nullptr ? "" : message;
}

void ClosePlugin(void* handle) {
  if (handle == nullptr) return;
#ifdef _WIN32
  FreeLibrary(static_cast<HMODULE>(handle));
#else
  dlclose(handle);
#endif
}

void* OpenPlugin(const std::string& path, std::string* error) {
#ifdef _WIN32
  const int wide_length = MultiByteToWideChar(
      CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
  if (wide_length <= 0) {
    *error = "could not convert plugin path to UTF-16: " + path;
    return nullptr;
  }
  std::vector<wchar_t> wide_path(static_cast<size_t>(wide_length));
  if (MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wide_path.data(),
                          wide_length) == 0) {
    *error = "could not convert plugin path to UTF-16: " + path;
    return nullptr;
  }
  HMODULE handle = LoadLibraryW(wide_path.data());
  if (handle == nullptr) {
    *error = "could not load " + path + " (Windows error " +
             std::to_string(GetLastError()) + ")";
    return nullptr;
  }
  return static_cast<void*>(handle);
#else
  dlerror();
  void* handle = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
  if (handle == nullptr) {
    const char* dl_error = dlerror();
    *error = "could not load " + path;
    if (dl_error != nullptr) {
      *error += ": ";
      *error += dl_error;
    }
  }
  return handle;
#endif
}

template <typename Function>
Function ResolvePluginSymbol(void* handle, const char* name,
                             const std::string& path, std::string* error) {
#ifdef _WIN32
  FARPROC symbol = GetProcAddress(static_cast<HMODULE>(handle), name);
  if (symbol == nullptr) {
    *error = path + " is missing required symbol " + name +
             " (Windows error " + std::to_string(GetLastError()) + ")";
    return nullptr;
  }
  return reinterpret_cast<Function>(symbol);
#else
  dlerror();
  void* symbol = dlsym(handle, name);
  const char* dl_error = dlerror();
  if (dl_error != nullptr || symbol == nullptr) {
    *error = path + " is missing required symbol " + name;
    if (dl_error != nullptr) {
      *error += ": ";
      *error += dl_error;
    }
    return nullptr;
  }
  return reinterpret_cast<Function>(symbol);
#endif
}

void AppendFfmpegError(const std::string& plugin_error) {
  if (!g_ffmpeg_error.empty()) g_ffmpeg_error += "; ";
  g_ffmpeg_error += plugin_error;
}

std::string RegistrationError(const std::string& path, LMFlowStatus status) {
  std::string message = path + " failed to register kernel plugin";
  if (!tls_plugin_error.empty()) {
    message += ": " + tls_plugin_error;
  } else {
    message += " (status " + std::to_string(status) + ")";
  }
  return message;
}

}  // namespace

void LoadKernelPlugins(const std::string& directory, bool load_ffmpeg) {
  std::lock_guard<std::mutex> lock(g_mutex);
  if (g_attempted) {
    if (!g_base_loaded) throw std::runtime_error(g_base_error);
    return;
  }
  g_attempted = true;
  g_base_error.clear();
  g_ffmpeg_error.clear();

  LMFlowKernelPluginApi api{};
  api.struct_size = sizeof(api);
  api.abi_version = LMFLOW_KERNEL_PLUGIN_ABI_VERSION;
  api.register_kernel = &RegisterKernelCallback;
  api.register_type = &RegisterTypeCallback;
  api.set_error = &SetErrorCallback;

  for (size_t i = 0; i < kPluginCount; ++i) {
    const PluginSpec& spec = kPlugins[i];
    if (spec.optional && !load_ffmpeg) continue;

    const std::string plugin_directory =
        spec.optional ? directory + "/kernels" : directory;
    const std::string path = plugin_directory + "/" + spec.filename;
    std::string plugin_error;
    void* handle = OpenPlugin(path, &plugin_error);
    if (handle == nullptr) {
      if (spec.optional) {
        AppendFfmpegError(plugin_error);
        continue;
      }
      g_base_error = plugin_error;
      throw std::runtime_error(g_base_error);
    }

    using AbiFunction = uint32_t (*)();
    using RegisterFunction = LMFlowStatus (*)(const LMFlowKernelPluginApi*);
    AbiFunction abi_version = ResolvePluginSymbol<AbiFunction>(
        handle, "lmflow_kernel_plugin_abi_version", path, &plugin_error);
    if (abi_version == nullptr) {
      if (spec.optional) {
        AppendFfmpegError(plugin_error);
      } else {
        g_base_error = plugin_error;
      }
      ClosePlugin(handle);
      if (!spec.optional) throw std::runtime_error(g_base_error);
      continue;
    }
    RegisterFunction register_plugin = ResolvePluginSymbol<RegisterFunction>(
        handle, "lmflow_kernel_plugin_register", path, &plugin_error);
    if (register_plugin == nullptr) {
      if (spec.optional) {
        AppendFfmpegError(plugin_error);
      } else {
        g_base_error = plugin_error;
      }
      ClosePlugin(handle);
      if (!spec.optional) throw std::runtime_error(g_base_error);
      continue;
    }
    if (abi_version() != LMFLOW_KERNEL_PLUGIN_ABI_VERSION) {
      plugin_error = path + " has an incompatible LMFlow plugin ABI version";
      if (spec.optional) {
        AppendFfmpegError(plugin_error);
      } else {
        g_base_error = plugin_error;
      }
      ClosePlugin(handle);
      if (!spec.optional) throw std::runtime_error(g_base_error);
      continue;
    }

    tls_plugin_error.clear();
    const LMFlowStatus status = register_plugin(&api);
    if (status != LMFLOW_OK) {
      plugin_error = RegistrationError(path, status);
      // Registration may have partially succeeded. Keep the library loaded so
      // any installed vtables remain valid, but do not retry it.
      g_plugin_handles[i] = handle;
      if (spec.optional) {
        AppendFfmpegError(plugin_error);
        continue;
      }
      g_base_error = plugin_error;
      throw std::runtime_error(g_base_error);
    }

    g_plugin_handles[i] = handle;
    g_plugin_loaded[i] = true;
    if (!spec.optional) g_base_loaded = true;
  }
}

bool HasFfmpegKernels() {
  std::lock_guard<std::mutex> lock(g_mutex);
  for (size_t i = 0; i < kPluginCount; ++i) {
    if (kPlugins[i].optional && g_plugin_loaded[i]) return true;
  }
  return false;
}

const std::string& FfmpegKernelLoadError() {
  std::lock_guard<std::mutex> lock(g_mutex);
  return g_ffmpeg_error;
}

}  // namespace lmflow
