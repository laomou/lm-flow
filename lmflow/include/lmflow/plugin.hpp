/*
 * plugin.hpp — C++ convenience layer for out-of-tree LMFlow kernel plugins.
 *
 * Include this header instead of flow.hpp in plugin translation units. It
 * enables deferred static registration, validates the host API, and flushes
 * all queued kernels/types from LMFLOW_REGISTER_KERNEL after the ABI check.
 */
#ifndef LMFLOW_PLUGIN_HPP_
#define LMFLOW_PLUGIN_HPP_

#include "plugin.h"

#ifndef LMFLOW_KERNEL_PLUGIN
#define LMFLOW_KERNEL_PLUGIN 1
#endif
#include "flow.hpp"

#ifndef LMFLOW_PLUGIN_EXPORT
#if defined(_WIN32)
#define LMFLOW_PLUGIN_EXPORT __declspec(dllexport)
#elif defined(__GNUC__) || defined(__clang__)
#define LMFLOW_PLUGIN_EXPORT __attribute__((visibility("default")))
#else
#define LMFLOW_PLUGIN_EXPORT
#endif
#endif

namespace lmflow {

inline LMFlowStatus RegisterKernelPlugin(const LMFlowKernelPluginApi* api) {
  if (!api) return LMFLOW_ERR_INVALID_ARG;
  if (api->struct_size < sizeof(LMFlowKernelPluginApi)) {
    if (api->set_error) api->set_error("LMFlow kernel plugin API struct is too small");
    return LMFLOW_ERR_ABI;
  }
  if (api->abi_version != LMFLOW_KERNEL_PLUGIN_ABI_VERSION) {
    if (api->set_error) api->set_error("LMFlow kernel plugin ABI version mismatch");
    return LMFLOW_ERR_ABI;
  }
  if (!api->register_kernel || !api->register_type) {
    if (api->set_error) api->set_error("LMFlow kernel plugin API callbacks are missing");
    return LMFLOW_ERR_INVALID_ARG;
  }
  if (plugin_detail::ActiveApi()) {
    if (api->set_error) api->set_error("LMFlow kernel plugin registered more than once");
    return LMFLOW_ERR_STATE;
  }
  if (lmflow_abi_version() != LMFLOW_ABI_VERSION) {
    if (api->set_error) api->set_error("LMFlow engine ABI version mismatch");
    return LMFLOW_ERR_ABI;
  }
  if (!plugin_detail::PendingError().empty()) {
    if (api->set_error) api->set_error(plugin_detail::PendingError().c_str());
    return LMFLOW_ERR_PANIC;
  }

  plugin_detail::ActiveApi() = *api;
  for (const auto& type : plugin_detail::PendingTypes()) {
    const LMFlowStatus status = api->register_type(type.id, type.name, type.size, type.align);
    if (status != LMFLOW_OK) {
      if (api->set_error && !plugin_detail::PendingError().empty()) {
        api->set_error(plugin_detail::PendingError().c_str());
      }
      return status;
    }
  }
  for (const auto& kernel : plugin_detail::PendingKernels()) {
    const LMFlowStatus status = api->register_kernel(
        kernel.name, kernel.vtable, nullptr, LMFLOW_KERNEL_LANGUAGE_CPP);
    if (status != LMFLOW_OK) return status;
  }
  plugin_detail::PendingTypes().clear();
  plugin_detail::PendingKernels().clear();
  return LMFLOW_OK;
}

}  // namespace lmflow

/* Emit the two required C entry points exactly once per plugin. */
#define LMFLOW_DEFINE_KERNEL_PLUGIN()                                                     \
  extern "C" LMFLOW_PLUGIN_EXPORT uint32_t lmflow_kernel_plugin_abi_version(void) {       \
    return LMFLOW_KERNEL_PLUGIN_ABI_VERSION;                                              \
  }                                                                                       \
  extern "C" LMFLOW_PLUGIN_EXPORT LMFlowStatus lmflow_kernel_plugin_register(             \
      const LMFlowKernelPluginApi* api) {                                                 \
    return lmflow::RegisterKernelPlugin(api);                                            \
  }

#endif /* LMFLOW_PLUGIN_HPP_ */
