/*
 * plugin.h — versioned C ABI for out-of-tree LMFlow kernel plugins.
 *
 * A plugin is a shared library loaded by the lmflow CLI. It exports:
 *   uint32_t lmflow_kernel_plugin_abi_version(void);
 *   LMFlowStatus lmflow_kernel_plugin_register(const LMFlowKernelPluginApi* api);
 *
 * The host validates the plugin ABI version before calling register. The plugin
 * must copy the API struct if it needs the callbacks after register returns.
 */
#ifndef LMFLOW_PLUGIN_H_
#define LMFLOW_PLUGIN_H_

#include "flow.h"

#ifndef LMFLOW_PLUGIN_EXPORT
#if defined(_WIN32)
#define LMFLOW_PLUGIN_EXPORT __declspec(dllexport)
#elif defined(__GNUC__) || defined(__clang__)
#define LMFLOW_PLUGIN_EXPORT __attribute__((visibility("default")))
#else
#define LMFLOW_PLUGIN_EXPORT
#endif
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define LMFLOW_KERNEL_PLUGIN_ABI_VERSION 1u

typedef struct LMFlowKernelPluginApi {
  /* Size of this struct in bytes. Must be at least sizeof(LMFlowKernelPluginApi). */
  uint32_t struct_size;
  uint32_t abi_version;
  LMFlowStatus (*register_kernel)(
      const char* name, const LMFlowKernelVTable* vt, void* factory,
      LMFlowKernelLanguage language);
  LMFlowStatus (*register_type)(
      uint64_t type_id, const char* name, size_t size, size_t align);
  /* Optional diagnostic callback. The host copies the message during the call. */
  void (*set_error)(const char* message);
} LMFlowKernelPluginApi;

LMFLOW_PLUGIN_EXPORT uint32_t lmflow_kernel_plugin_abi_version(void);
LMFLOW_PLUGIN_EXPORT LMFlowStatus lmflow_kernel_plugin_register(
    const LMFlowKernelPluginApi* api);

#ifdef __cplusplus
}
#endif

#endif /* LMFLOW_PLUGIN_H_ */
