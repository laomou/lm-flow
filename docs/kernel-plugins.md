# LMFlow kernel plugins

The CLI can load out-of-tree C/C++ kernels at startup without rebuilding LMFlow. Plugins use the
stable C ABI in `lmflow/plugin.h` and `lmflow/plugin.hpp`; they register the same kernel vtables and
packet types as statically linked kernels.

## Using plugins

Put a plugin in the **`kernels/` directory next to the `lmflow` executable**, or add directories to
`LMFLOW_KERNEL_PATH` (the platform path-list separator is `:` on Unix and `;` on Windows):

```text
lmflow-install/
  bin/
    lmflow
    kernels/
      liblmflow_example.so       # .dylib on macOS, .dll on Windows
```

```bash
lmflow kernels --json
lmflow check-config graph.yaml --json
lmflow run graph.yaml --json
LMFLOW_KERNEL_PATH=/opt/lmflow-plugins lmflow kernels --json
```

`check-config`, `run`, and `kernels` load plugins. `--help` and `--version` do not. Discovery is
non-recursive, scans the executable-adjacent directory before `LMFLOW_KERNEL_PATH`, sorts paths
for deterministic order, and canonicalizes paths so the same file is not loaded twice. The current
working directory is **never** searched. A missing plugin directory is ignored; an unreadable
directory, missing entry point, ABI mismatch, or registration error fails the command with exit code
1 before graph execution.

Plugin handles and their code remain loaded until the CLI exits. There is no unload API. Kernel
names share one global registry with built-ins: duplicate names are rejected. Exact duplicate
custom type descriptors are idempotent; conflicting descriptors are rejected.

## Bundled C++ kernels

When `LMFLOW_BUILD_CLI=ON`, the CLI contains only the Rust `FileSource` and `FileSink` host adapters;
all 23 bundled base/image C++ kernels are always compiled into `kernels/liblmflow_cpp_plugin`
beside the executable. Moving or copying the CLI without that directory removes the C++ kernel
inventory. There is no statically linked CLI mode.

The static `lmflow_kernels.a` target is still built and installed as the explicit
`lmflow::kernels` target for C/C++ SDK consumers that want direct static registration. It is not
linked into `lmflow::lmflow`, the Python extension, or the CLI. Optional FFmpeg kernels remain
separate `liblmflow_audio_plugin` and `liblmflow_video_plugin` modules when
`LMFLOW_BUILD_FFMPEG_PLUGINS=ON`.

## Bundled Python base kernels

When `LMFLOW_BUILD_PYTHON=ON`, `_lmflow` links the shared LMFlow core and loads the same bundled
base/image kernels from `liblmflow_cpp_plugin` at import time. This base plugin is required: a
missing or incompatible plugin fails `import lmflow` with a clear diagnostic. FFmpeg media
plugins are the only optional kernel plugins.

## Optional Python FFmpeg plugins

When `LMFLOW_BUILD_PYTHON=ON`, `LMFLOW_BUILD_FFMPEG_PLUGINS=ON` builds `liblmflow_ffmpeg_audio_plugin` and
`liblmflow_ffmpeg_video_plugin` under the Python package's `kernels/` directory. The extension
links the shared LMFlow core, and the plugins use the same C ABI as CLI plugins. Unlike the CLI,
Python treats only these FFmpeg plugins as optional: each is attempted independently, and a
loader, ABI, registration, or FFmpeg failure is recorded without failing `import lmflow`.

These plugins are compiled against FFmpeg 7.x headers but have no link-time FFmpeg dependency.
At registration time they resolve versioned FFmpeg 7.x shared libraries with `dlopen`/`dlsym`,
validate all required symbols and ABI major versions, and retain the handles for the process
lifetime. `lmflow.has_ffmpeg_kernels()` reports whether either plugin loaded;
`lmflow.ffmpeg_kernel_load_error()` returns diagnostics, including partial-load failures.
`LMFLOW_FFMPEG_LIBRARY_DIR` adds a nonstandard runtime search directory, while
`LMFLOW_DISABLE_FFMPEG_KERNELS=1` skips loading entirely.

If FFmpeg 7.x development files are not found during configuration, CMake warns and disables this
option, producing a base extension without the media plugins.

## Authoring a C++ plugin

Use a shared-library target, not an executable or static archive. Include `lmflow/plugin.hpp`
instead of `lmflow/flow.hpp` in every translation unit that registers kernels or custom types.
This defers static registration until the CLI has validated the plugin ABI.

```cpp
#include <lmflow/plugin.hpp>

class DoubleKernel : public lmflow::Kernel {
 public:
  static void GetContract(lmflow::Contract& c) {
    c.InputSetBuiltin(0, LMFLOW_TYPE_I64);
    c.OutputSetBuiltin(0, LMFLOW_TYPE_I64);
  }

  lmflow::Status Open(lmflow::Context&) override {
    return lmflow::Status::Ok();
  }

  lmflow::Status Process(lmflow::Context& cc) override {
    int64_t value = 0;
    LMFLOW_RET_CHECK_MSG(cc, cc.Input(0).AsI64(&value), "input is not an integer packet");
    cc.Emit(0, lmflow::Packet::FromI64(value * 2));
    return lmflow::Status::Ok();
  }
};

namespace {
lmflow::KernelRegistration<DoubleKernel> g_double_registration("ExampleDouble");
}  // namespace
LMFLOW_DEFINE_KERNEL_PLUGIN()
```

```cmake
add_library(lmflow_example MODULE example.cc)
target_compile_features(lmflow_example PRIVATE cxx_std_17)
target_include_directories(lmflow_example PRIVATE /path/to/lmflow/lmflow/include)
# The host exports lmflow_* symbols; do not link a second copy of the engine.
```

For an installed SDK, add its `include/` directory to the plugin target's include path. Do not link
the engine or bundled kernel archive into the plugin: kernel and packet registrations must go
through the host callbacks.

`flow.hpp` hides the per-plugin registration queue and API state from dynamic symbol lookup. This keeps
independent plugins from sharing inline function-local state through ELF symbol interposition. Keep those
internals hidden when applying custom visibility flags; only the two C entry points need default visibility.

### Platform link requirements

The CLI exports the `lmflow_*` C ABI from its executable. Plugins must leave those symbols
unresolved for the host to supply:

| Platform | Plugin suffix | Link requirement |
|---|---|---|
| Linux | `.so`, `.so.*` | Shared module with unresolved `lmflow_*` symbols; do not link `liblmflow.so` or `liblmflow.a`. |
| macOS | `.dylib` | Link with `-Wl,-undefined,dynamic_lookup`; do not link a second LMFlow framework/library. |
| Windows | `.dll` | Link against the `lmflow.exe` import library (`lmflow_cli.lib` beside the CLI when built by CMake). Plugins need the matching MSVC runtime. |

On Linux, a plugin compiled with a different C++ standard library ABI from the host is not safe.
On Windows, do not place another `lmflow*.dll` in the plugin search path. Keep each plugin and its
own dependencies in an explicitly trusted installation directory.

## ABI and failure behavior

- A plugin exports `lmflow_kernel_plugin_abi_version()` and
  `lmflow_kernel_plugin_register(const LMFlowKernelPluginApi*)`.
- The current plugin ABI version is **1**. The CLI validates it before calling registration.
- The API contains kernel registration, custom type registration, and an optional error callback.
  The C++ helper validates the API struct size/version and copies the callbacks before queued
  registrations are flushed.
- Registration is transactional only in the sense that any failure aborts CLI startup; the process
  does not continue with a partially loaded plugin set. A failed load does not unload already loaded
  plugins, but the CLI exits immediately.
- Both the plugin ABI and `lmflow_abi_version()` must match. Bump the plugin ABI when the callback
  table layout or semantics change incompatibly.

## Trust boundary

Loading a plugin executes native code inside the CLI process. A plugin has the same privileges as
the host and can crash it. Only install plugins from trusted sources. Do not use a writable shared
directory or the working directory as a plugin path. ABI checks are compatibility checks, **not**
signature verification. Use OS-level permissions and code-signing policy to protect plugin
locations.

## Tests

Configure with `-DLMFLOW_BUILD_CLI=ON -DLMFLOW_BUILD_TESTS=ON` and run:

```bash
ctest --test-dir build -R kernel_plugin_cli --output-on-failure
```

The integration test builds real shared-library fixtures and covers default discovery,
`LMFLOW_KERNEL_PATH`, working-directory exclusion, canonical-path deduplication, graph execution,
custom C++ packet types, independent plugins loaded together, ABI mismatch, missing entry points, and
duplicate registration.
