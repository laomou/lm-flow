# lm-flow

**English** | [简体中文](README.zh-CN.md)

[![crates.io](https://img.shields.io/crates/v/lmflow.svg?logo=rust)](https://crates.io/crates/lmflow)
[![PyPI](https://img.shields.io/pypi/v/pylmflow.svg?logo=pypi&logoColor=white)](https://pypi.org/project/pylmflow/)
[![docs](https://img.shields.io/badge/docs-lm--flow-blue)](https://laomou.github.io/lm-flow/)
[![ci](https://github.com/laomou/lm-flow/actions/workflows/ci.yml/badge.svg)](https://github.com/laomou/lm-flow/actions/workflows/ci.yml)
[![license](https://img.shields.io/badge/license-Apache--2.0-blue.svg)](LICENSE)

A dataflow-graph engine: computation is described as a **directed graph** — nodes are **kernels**, and **timestamped packets** flow along the edges. The engine is written in Rust (scheduling, threads, queues, topology) and exposes a single stable **C ABI**; kernels can be written in **Rust**, **C++** or **Python**.

📖 **Documentation**: <https://laomou.github.io/lm-flow/> — [Rust](https://laomou.github.io/lm-flow/rust/) · [C / C++](https://laomou.github.io/lm-flow/cpp/) · [Python](https://laomou.github.io/lm-flow/python/)

```text
  Host (Rust / C++ / Python) ── drives the graph
        │  C ABI  (lmflow/flow.h)
        ▼
  Engine (Rust): scheduler · executors · edge queues · topology · YAML
        │  C ABI  (callbacks)
        ▼
  Kernels: Rust (trait Kernel)  /  C++ (flow.hpp sugar)  /  Python
```

## Layout

First-party source lives under `lmflow/`; build files and the vendored submodule sit at the repo root (which is also the Python project root, so wheels bundle everything they need).

```text
lm-flow/
├── lmflow/                    All first-party source
│   ├── core/                  Engine — the `lmflow` crate, pure Rust by default (→ liblmflow.a)
│   │   ├── Cargo.toml · Cargo.lock
│   │   └── src/ · tests/ · benches/
│   ├── cli/                   Command-line interface — the `lmflow-cli` crate (bin/lmflow)
│   │   ├── build.rs            Opt-in native kernel archive linkage
│   │   ├── Cargo.toml · Cargo.lock
│   │   └── src/ · tests/
│   ├── include/lmflow/        Public core headers — flow.h · flow.hpp · mat.hpp · flow_platform_log.hpp
│   ├── adapters/opencv/       Optional OpenCV adapter — <lmflow/opencv.hpp> · lmflow::opencv
│   ├── cpp/                   C++ side (not the engine) — kernels/ (26 built-ins) · abi_assert.cc · tests/
│   ├── python/                pybind11 bindings (src/) + the lmflow package + CMakeLists
│   └── examples/              each example is self-contained: examples/<lang>/<name>/
│       ├── cpp/               hello_world/, custom_type/  (find_package or build-from-source)
│       ├── rust/              hello_world/  (a standalone cargo project)
│       ├── cli/                FileSource → C++ ScaleKernel → FileSink
│       ├── python/            hello_world/, async_pipeline/, realtime_pipeline/, opencv_pipeline/
│       └── {android,ios,harmonyos}/hello_world/   mobile integration examples
├── third_party/pybind11/      vendored git submodule (only used to build the Python wheel)
├── cmake/                     engine.cmake · install-sdk.cmake · find_package config
├── docs/                      design.md (authoritative design doc, Chinese) · web/ (doc-site sources)
├── CHANGELOG.md               Release notes (crate · wheel · native SDK share one version)
├── CMakeLists.txt             Top-level build (drives cargo; C/C++ SDK + Python extension)
└── pyproject.toml             Python wheel (scikit-build-core → the same CMake)
```

## Core concepts

| Concept | Description |
|---|---|
| `Graph` | A computation graph described in YAML; handles init, start, input-close and termination |
| `Node` | A node in the graph, holding one kernel instance |
| `Kernel` | User-written compute logic implementing `Open/Process/Close` |
| `Edge/Port` | Edges and ports connect producers to consumers by name; an edge carries a queue of timestamped packets |
| `Packet` | A packet = an immutable shared payload + a timestamp |
| `Contract` | Port type contract, declared by the kernel in `GetContract` |
| `Poller/Observer` | Pull or push graph output; bounded Pollers support block/drop/latest policies |

Concrete port contracts are checked across edges while the graph is built, so a known
`I64 → F64` connection fails before execution. An `any` endpoint keeps runtime packet checks,
and a kernel's emitted packets must also satisfy its own output contract.

## Quick start

Rust — from crates.io, **no C++ toolchain needed**:

```bash
cargo add lmflow
```

```rust
use lmflow::{register_kernel, Graph, Kernel, KernelCtx, Packet};

#[derive(Default)]
struct Double;
impl Kernel for Double {
    fn process(&mut self, cc: &mut KernelCtx) -> lmflow::Result<()> {
        let v = cc.input(0).and_then(|p| p.as_i64()).unwrap_or(0);
        cc.emit(0, Packet::from_i64(v * 2))
    }
}

register_kernel::<Double>("Double")?;          // register before building the graph
let g = Graph::from_yaml(yaml)?;
```

The published crate is the **pure-Rust engine**. The 26 bundled C++ kernels are a separate CMake
component and are never compiled by the core crate.

To unit-test a single kernel, use `KernelRunner` from Rust,
`lmflow::KernelRunner` from C++, or `lmflow.KernelRunner` from Python. It directly
drives `get_contract`/`open`/`process`/`close` without parsing graph YAML or starting
graph executors:

```python
runner = lmflow.KernelRunner("MyKernel", input_ports=1, output_ports=1)
runner.add_input(0, value, ts=7)
runner.process(7)
result = runner.try_next(0)
runner.close()
```

Working in this repo instead (the engine crate is `lmflow/core`):

```bash
cd lmflow/core
cargo build     # pure-Rust engine, no C++ compiled
cargo test      # unit tests + ABI layout + Rust-kernel tests

# C++ kernels are built and tested through the root CMake project:
cd ../..
cmake -B build
cmake --build build
ctest --test-dir build
```

Python:

```bash
pip install pylmflow                # prebuilt wheels (Linux manylinux / macOS)
```

```python
import lmflow

@lmflow.kernel("Double")
class Double(lmflow.Kernel):
    def process(self, cc):
        cc.emit(0, cc.input(0).as_int() * 2)

g = lmflow.Graph.from_yaml("""
nodes:
  - { name: d, kernel: Double, input_ports: [in], output_ports: [out] }
input_ports: [in]
output_ports: [out]
""")
out = g.add_poller("out")
g.start()
g.input("in").send(21, ts=0)
print(out.next(timeout=5.0).as_int())   # 42
g.close_all_inputs(); g.wait_done(timeout=5.0)
```

Linux/macOS wheels also include all eleven FFmpeg audio/video C++ kernels (`AudioCapture`,
`AudioFileRead`, `AudioFileWrite`, `AudioDecode`, `AudioEncode`, `VideoCapture`,
`VideoFileRead`, `VideoFileWrite`, `VideoDecode`, `VideoEncode`, and `MediaMux`) as optional plugins.
The plugins load compatible **FFmpeg 7.x** shared libraries from the host at import time;
the wheel itself contains no FFmpeg binaries. If FFmpeg is missing or incompatible, import
still succeeds and only the media kernels are unavailable. Use
`lmflow.has_ffmpeg_kernels()` to check availability and
`lmflow.ffmpeg_kernel_load_error()` for diagnostics. Set
`LMFLOW_FFMPEG_LIBRARY_DIR` for a nonstandard library directory, or
`LMFLOW_DISABLE_FFMPEG_KERNELS=1` to skip plugin loading. Windows wheels currently ship
only the base/image kernels. Capture inputs depend on OS devices/drivers (ALSA/V4L2 on
Linux, AVFoundation on macOS). See `lmflow/examples/ffmpeg/` for graph examples.

Python kernel-side APIs are declared in `lmflow/python/lmflow/__init__.pyi`,
so IDEs and type checkers can discover `Context.side_packet`,
`Context.input_timestamp`, `Packet.timestamp`, and the other pybind11 methods.
For `DelegatingExecutor` event-loop hosts, `Graph.pump_steps(max_steps)` provides
a bounded alternative to repeatedly calling `Graph.pump_step()`.

> Only prebuilt wheels are published — if no wheel matches your platform, `pip install` fails rather than compiling on your machine. To build locally instead, clone with submodules and build the wheel from source (needs a Rust toolchain, CMake, and FFmpeg development libraries on Linux/macOS):
>
> ```bash
> git clone --recursive https://github.com/laomou/lm-flow
> pip install ./lm-flow          # scikit-build-core drives CMake → cargo + pybind11
> ```

A kernel looks like this (C++, using the sugar layer):

```cpp
class PassThroughKernel : public lmflow::Kernel {
 public:
  static void GetContract(lmflow::Contract& c) { c.InputSetAny(0); c.OutputSetAny(0); }
  lmflow::Status Process(lmflow::Context& cc) override {
    cc.Forward(0, 0);                      // zero-copy passthrough
    return lmflow::Status::Ok();
  }
};
```

A graph looks like this (YAML):

```yaml
nodes:
  - name: "scale"
    kernel: "ScaleKernel"
    input_ports: ["in"]
    output_ports: ["out"]
    options: { factor: 3 }
input_ports: ["in"]
output_ports: ["out"]
```

See [`docs/design.md`](docs/design.md) for the full design.

### Command-line interface

The `lmflow` binary validates graphs, runs self-contained graphs, and lists
registered kernels:

```bash
cargo run --manifest-path lmflow/cli/Cargo.toml --bin lmflow -- \
  check-config graph.yaml [--json|--dot] [-- <key=value>...]
cargo run --manifest-path lmflow/cli/Cargo.toml --bin lmflow -- \
  run graph.yaml [--json] [-- <key=value>...]
cargo run --manifest-path lmflow/cli/Cargo.toml --bin lmflow -- \
  kernels --json
cargo run --manifest-path lmflow/cli/Cargo.toml --bin lmflow -- --help
cargo run --manifest-path lmflow/cli/Cargo.toml --bin lmflow -- --version
```

The CLI lives in its own `lmflow/cli` crate, so `lmflow/core` stays a pure engine
library without CLI-only dependencies or C++ link hooks.

`check-config` parses YAML, resolves `include`, expands subgraphs, and validates
ports, topology, queue policies, and executor references without loading kernels
or starting worker threads. `run` performs the same graph build, starts all
executors, waits for completion, and exits nonzero on configuration or runtime
failures. `kernels --json` emits deterministic, sorted JSON with each kernel's
implementation language.

Both `check-config` and `run` accept task parameters after `--`. YAML scalar values may
reference `${key}`, including inside flow sequences such as `input_ports: [${port}]`:

```bash
lmflow run task.yaml -- input=numbers.txt output=doubled.txt factor=2
lmflow check-config task.yaml --json -- input=numbers.txt output=doubled.txt factor=2
```

A whole-value placeholder preserves the parameter's parsed scalar type (`factor=2`
becomes an integer); embedded placeholders insert raw text (`output-${name}.txt`).
Parameter values are parsed independently as scalars and inserted only after the
document is parsed, so they cannot change YAML structure. Missing placeholders,
duplicate keys, invalid keys, unused parameters, and placeholders in mapping keys are errors.
Substitution also applies to recursively included YAML files and happens before
relative `options.path` resolution.

`run` includes two CLI-only Rust kernels for minimal file pipelines:

- `FileSource` reads one `i64` per non-blank line and emits packets on output port 0.
- `FileSink` consumes `i64` packets on input port 0 and writes one value per line.

Their `options.path` values are resolved relative to the task YAML file. JSON is
written only to stdout; engine and kernel logs always go to stderr. Bad YAML,
unknown kernels, invalid graphs, and runtime errors produce clear diagnostics and
a nonzero exit status.

To include the bundled C++ kernels in the CLI, enable `LMFLOW_BUILD_CLI` in the
root CMake build. The CLI keeps only `FileSource`/`FileSink` built in and always
loads all 26 base/image C++ kernels from `kernels/` beside the executable. The base plugin also provides `ImageSequenceRead`/`ImageSequenceWrite` for numbered image files and `ImageToAscii` for converting any U8 image or decoded video frame into terminal text. A complete Source → transform → Sink example is
available at [`lmflow/examples/cli`](lmflow/examples/cli):

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release \
  -DLMFLOW_BUILD_CLI=ON -DLMFLOW_BUILD_TESTS=OFF
cmake --build build
./lmflow/cli/target/release/lmflow \
  run lmflow/examples/cli/task.yaml --json
```

The JSON output is suitable for CI tooling. An editor schema is available at
[`docs/lmflow-config.schema.json`](docs/lmflow-config.schema.json).

## Native SDK (C / C++ / mobile)

C/C++ and mobile hosts don't use pip — they use the **headers + library** directly. Each tagged GitHub Release ships per-platform `lmflow-<version>-<platform>.tar.gz` (Linux x86_64/aarch64, macOS arm64, iOS arm64, Android arm64):

```text
lmflow-v0.4.0-linux-x86_64/
├── bin/lmflow          executable CLI (desktop archives)
├── bin/kernels/       liblmflow_cpp_plugin + optional media plugins
├── include/lmflow/   flow.h · flow.hpp · flow_platform_log.hpp
└── lib/       liblmflow_core.a · liblmflow_kernels.a · liblmflow.so
```

Desktop archives load all 26 base/image C++ kernels from `bin/kernels/liblmflow_cpp_plugin` and keep only the two Rust file adapters built into `bin/lmflow`. FFmpeg variants are published as `lmflow-<version>-linux-x86_64-ffmpeg.tar.gz` and `lmflow-<version>-macos-arm64-ffmpeg.tar.gz`; they add all 11 audio/video kernels as separate plugins under `bin/kernels/` while keeping `bin/lmflow` FFmpeg-free. Keep that directory beside the executable. The archives do not bundle FFmpeg; the target machine still needs the FFmpeg 5.1+ shared libraries (for example, `sudo apt install ffmpeg` on Debian/Ubuntu or `brew install ffmpeg` on macOS).

iOS and Android archives contain the SDK libraries but do not ship the desktop CLI.

```cmake
# Recommended: the target preserves all static kernel registrars cross-platform.
find_package(lmflow REQUIRED)
target_link_libraries(my_host PRIVATE lmflow::kernels)
```

Without CMake, retain the complete kernels archive explicitly:

```bash
g++ -std=c++17 -Iinclude my_host.cc \
  -Wl,--whole-archive lib/liblmflow_kernels.a -Wl,--no-whole-archive \
  lib/liblmflow_core.a -lpthread -ldl -lm -o my_host
```

Or build the native SDK locally:

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release \
  -DLMFLOW_BUILD_SHARED_LIBS=ON -DLMFLOW_BUILD_CLI=ON
cmake --build build
```

### Build & consume with CMake

CMake is the top-level build for the C++/native side. Cargo builds the pure Rust core, while
CMake always builds the bundled base/image kernels as plugins for enabled hosts. A static
`liblmflow_kernels.a` is also available as an explicit native-SDK integration target:

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release \
  -DLMFLOW_BUILD_SHARED_LIBS=ON \
  -DLMFLOW_BUILD_CLI=ON
cmake --build build
ctest --test-dir build                       # native tests + CLI smoke test
cmake --install build --prefix /opt/lmflow   # → headers + lib + bin/lmflow + CMake package
```

The main build switches are:

- `LMFLOW_BUILD_SHARED_LIBS=ON` (default): install `liblmflow_core.so` and the core-only `liblmflow.so`.
- `LMFLOW_BUILD_SHARED_LIBS=OFF`: expose static CMake targets backed by `liblmflow_core.a` and `liblmflow_kernels.a`.
- `LMFLOW_BUILD_CLI=ON`: build and install `bin/lmflow` with Rust `FileSource`/`FileSink` built in. All 26 base/image C++ kernels are always built as `bin/kernels/liblmflow_cpp_plugin`; there is no static-kernel CLI mode.
- `LMFLOW_BUILD_PYTHON=ON`: build the Python extension, which always loads the bundled base/image kernels from `liblmflow_cpp_plugin`. Python requires `LMFLOW_BUILD_SHARED_LIBS=ON`.
- `LMFLOW_BUILD_FFMPEG_PLUGINS=ON` (default: `OFF`): build the optional media kernels as plugins for enabled hosts. CLI plugins are installed under `bin/kernels/`. Python plugins are installed under `lmflow/kernels/` and load FFmpeg 7.x at runtime; CMake warns and skips only those Python plugins if FFmpeg 7.x development files are unavailable. At least one plugin host must be enabled.

The CLI FFmpeg plugins require FFmpeg 5.1+ as an external target-platform dependency discovered with `pkg-config`; install the development packages (including `libavdevice`) before enabling them. Python plugin mode compiles against FFmpeg 7.x headers but does not link FFmpeg into the extension or plugins. `lmflow::kernels` remains available for native consumers that explicitly want static bundled-kernel registration; `lmflow::lmflow` is core-only. See [the FFmpeg examples](lmflow/examples/ffmpeg/README.md) for plugin packaging, audio/video graphs, and platform notes.

Consumers choose the desired boundary:

```cmake
find_package(lmflow REQUIRED)
target_link_libraries(my_app PRIVATE lmflow::kernels)    # core + static bundled base/image kernels
# target_link_libraries(my_app PRIVATE lmflow::lmflow)     # core only
# target_link_libraries(my_app PRIVATE lmflow::core)       # selected pure-core variant
# target_link_libraries(my_app PRIVATE lmflow::core_static)
```

> Rust developers use `cargo` in `lmflow/core` for the engine and `lmflow/cli` for the command-line interface; Python users just `pip install pylmflow` (prebuilt wheels). The wheel is built by **scikit-build-core driving this same root CMake** (`-DLMFLOW_BUILD_PYTHON=ON`), so there is one build definition, not three.

Asyncio applications can consume typed output events without polling:

```python
events = graph.events("out")
async for event in events:
    if isinstance(event, lmflow.PacketEvent):
        handle(event.packet)
    elif isinstance(event, lmflow.TimestampBoundEvent):
        advance_watermark(event.timestamp)
    else:  # DoneEvent
        break
```

`events()` starts the graph on first iteration and shares the same event-loop wakeup driver as
`graph.run_async()`, so multiple output ports can be consumed concurrently.

The C ABI is the only stable interface (`lmflow/flow.h`). `flow.hpp` adds header-only C++ RAII
host wrappers (`lmflow::Graph`, `lmflow::Input`, `lmflow::Poller`) with Rust-compatible method
names, plus the existing C++ kernel authoring sugar. `mat.hpp` adds a thin RAII wrapper around
the Rust-native `Mat` / `LMFlowMat` C ABI for direct buffer access. `flow_platform_log.hpp` bridges
engine logs to the platform logger (logcat / os_log / HiLog). OpenCV interop is a separate opt-in
component under `adapters/opencv`, exposed as `<lmflow/opencv.hpp>` and the CMake target `lmflow::opencv`.

Out-of-tree native kernels can be packaged as runtime plugins next to the CLI or in
`LMFLOW_KERNEL_PATH`; see [Kernel plugins](docs/kernel-plugins.md) for discovery rules,
the versioned ABI, and C++ authoring instructions.

Mobile integration examples: [`lmflow/examples/android/hello_world`](lmflow/examples/android/hello_world) (JNI), [`lmflow/examples/ios/hello_world`](lmflow/examples/ios/hello_world) (Swift), [`lmflow/examples/harmonyos/hello_world`](lmflow/examples/harmonyos/hello_world) (NAPI).

The asyncio production host example is [`lmflow/examples/python/async_pipeline`](lmflow/examples/python/async_pipeline). It demonstrates event-loop wakeups, typed output events, timeout cancellation, and graceful cleanup.

## Performance benchmarks

Benchmarks are split by boundary so measuring C++ never adds a second C++ build
path to the pure Rust core:

```bash
cd lmflow/core
cargo bench --bench dispatch    # scheduler/executor dispatch
cargo bench --bench throughput  # Rust Input → Graph → Poller
cargo bench --bench packet      # Packet clone and copy-on-write
```

See [`lmflow/benchmarks/README.md`](lmflow/benchmarks/README.md) for complete
C/C++ SDK and Python/NumPy binding benchmarks. CI compiles benchmark targets but
does not enforce noisy timing thresholds on shared runners.

## Documentation

<https://laomou.github.io/lm-flow/> — one site, three API surfaces:

| Surface | Reference | Generated from |
|---|---|---|
| Rust | [`/rust/`](https://laomou.github.io/lm-flow/rust/) (tracks `main`) · [docs.rs/lmflow](https://docs.rs/lmflow) (released version) | doc comments in `lmflow/core/src/` |
| C / C++ | [`/cpp/`](https://laomou.github.io/lm-flow/cpp/) — hand-written guide | `lmflow/include/lmflow/flow.h`, the authoritative ABI definition |
| Python | [`/python/`](https://laomou.github.io/lm-flow/python/) | docstrings in `lmflow/python/lmflow/__init__.py` |

The design document — scheduling model, timestamp and termination semantics, lock ordering rules and the decision log — is [`docs/design.md`](docs/design.md) (Chinese, authoritative), also rendered at [`/design/`](https://laomou.github.io/lm-flow/design/).

Release notes are in [`CHANGELOG.md`](CHANGELOG.md).

The site is built and deployed by [`.github/workflows/docs.yml`](.github/workflows/docs.yml) on every push to `main`; the hand-written pages live in [`docs/web/`](docs/web). To preview it locally:

```bash
pip install pdoc                                    # also brings markdown2 + pygments
cargo doc --no-deps --manifest-path lmflow/core/Cargo.toml
python docs/web/build.py site
cp -R lmflow/core/target/doc/. site/rust/ && rm -f site/rust/.lock
python -m pdoc lmflow -o site/python                # needs `pip install .` first
python -m http.server -d site 8000
```
