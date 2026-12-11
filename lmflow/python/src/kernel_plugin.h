#ifndef LMFLOW_PYTHON_SRC_KERNEL_PLUGIN_H_
#define LMFLOW_PYTHON_SRC_KERNEL_PLUGIN_H_

#include <string>

namespace lmflow {

// Loads the required bundled base/image plugin and then the optional FFmpeg
// audio/video plugins from directory. The operation is idempotent. Successfully
// registered plugin handles are kept for the lifetime of the process because
// their kernel vtables remain in use. Throws std::runtime_error if the required
// base plugin cannot be loaded; optional FFmpeg failures are reported separately.
void LoadKernelPlugins(const std::string& directory, bool load_ffmpeg);
bool HasFfmpegKernels();
const std::string& FfmpegKernelLoadError();

}  // namespace lmflow

#endif  // LMFLOW_PYTHON_SRC_KERNEL_PLUGIN_H_
