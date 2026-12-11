// Entry point for the optional FFmpeg audio kernel plugin.
#include "lmflow/plugin.hpp"

#ifdef LMFLOW_FFMPEG_RUNTIME_LOADER
#include "ffmpeg_runtime.hpp"

extern "C" LMFLOW_PLUGIN_EXPORT uint32_t lmflow_kernel_plugin_abi_version(void) {
  return LMFLOW_KERNEL_PLUGIN_ABI_VERSION;
}

extern "C" LMFLOW_PLUGIN_EXPORT LMFlowStatus lmflow_kernel_plugin_register(
    const LMFlowKernelPluginApi* api) {
  if (!lmflow::ffmpeg_runtime::Load()) {
    if (api && api->set_error) api->set_error(lmflow::ffmpeg_runtime::LastError());
    return LMFLOW_ERR_UNSUPPORTED;
  }
  return lmflow::RegisterKernelPlugin(api);
}
#else
LMFLOW_DEFINE_KERNEL_PLUGIN()
#endif
