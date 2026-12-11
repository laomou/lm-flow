#pragma once

// Bundled kernels compile into either the SDK archive or a CLI plugin. Plugin
// builds must select the deferred-registration header before flow.hpp is seen.
#ifdef LMFLOW_KERNEL_PLUGIN
#include "lmflow/plugin.hpp"
#else
#include "lmflow/flow.hpp"
#endif
