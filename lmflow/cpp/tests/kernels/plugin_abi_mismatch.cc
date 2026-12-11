// Test-only plugin that advertises an unsupported ABI version.
#include "lmflow/plugin.h"

#include <cstdint>

#if defined(_WIN32)
#define TEST_PLUGIN_EXPORT __declspec(dllexport)
#elif defined(__GNUC__) || defined(__clang__)
#define TEST_PLUGIN_EXPORT __attribute__((visibility("default")))
#else
#define TEST_PLUGIN_EXPORT
#endif

extern "C" TEST_PLUGIN_EXPORT uint32_t lmflow_kernel_plugin_abi_version() {
  return LMFLOW_KERNEL_PLUGIN_ABI_VERSION + 1u;
}

extern "C" TEST_PLUGIN_EXPORT LMFlowStatus lmflow_kernel_plugin_register(
    const LMFlowKernelPluginApi*) {
  return LMFLOW_ERR_INVALID_ARG;
}
