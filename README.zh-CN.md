# lm-flow

[English](README.md) | **简体中文**

[![crates.io](https://img.shields.io/crates/v/lmflow.svg?logo=rust)](https://crates.io/crates/lmflow)
[![PyPI](https://img.shields.io/pypi/v/pylmflow.svg?logo=pypi&logoColor=white)](https://pypi.org/project/pylmflow/)
[![docs](https://img.shields.io/badge/docs-lm--flow-blue)](https://laomou.github.io/lm-flow/)
[![ci](https://github.com/laomou/lm-flow/actions/workflows/ci.yml/badge.svg)](https://github.com/laomou/lm-flow/actions/workflows/ci.yml)
[![license](https://img.shields.io/badge/license-Apache--2.0-blue.svg)](LICENSE)

一个数据流图计算框架:把计算描述成**有向图**,节点是**算子(Kernel)**,边上流动**带时间戳的数据包(Packet)**。
引擎用 Rust 实现(调度、线程、队列、拓扑),对外只暴露一层稳定的 **C ABI**;算子可以用 **Rust**、**C++** 或 **Python** 编写。

📖 **文档**:<https://laomou.github.io/lm-flow/> —— [Rust](https://laomou.github.io/lm-flow/rust/) · [C / C++](https://laomou.github.io/lm-flow/cpp/) · [Python](https://laomou.github.io/lm-flow/python/)

```text
  宿主(Rust / C++ / Python) ── 驱动图
        │  C ABI  (lmflow/flow.h)
        ▼
  引擎(Rust):调度器 · 执行器 · 边队列 · 拓扑 · YAML
        │  C ABI  (回调)
        ▼
  算子:Rust(trait Kernel) / C++(flow.hpp 糖层) / Python
```

## 目录结构

第一方源码都在 `lmflow/` 下;构建文件与 vendored 子模块在仓库根(仓库根同时也是 Python 项目根,
打 wheel 时需要的东西都在项目内,不会丢)。

```text
lm-flow/
├── lmflow/                    第一方源码
│   ├── core/                  引擎 —— `lmflow` crate,默认纯 Rust(→ liblmflow.a)
│   │   ├── Cargo.toml · Cargo.lock
│   │   └── src/ · tests/ · benches/
│   ├── cli/                   命令行接口 —— `lmflow-cli` crate(bin/lmflow)
│   │   ├── build.rs           CLI 可选链接原生 kernel 归档
│   │   ├── Cargo.toml · Cargo.lock
│   │   └── src/ · tests/
│   ├── include/lmflow/        核心公共头 —— flow.h · flow.hpp · mat.hpp · flow_platform_log.hpp
│   ├── adapters/opencv/       可选 OpenCV adapter —— <lmflow/opencv.hpp> · lmflow::opencv
│   ├── cpp/                   C++ 侧(非引擎)—— kernels/(26 个内置算子)· abi_assert.cc · tests/
│   ├── python/                pybind11 绑定(src/)+ lmflow 包 + CMakeLists
│   └── examples/              每个示例是独立工程:examples/<lang>/<name>/
│       ├── cpp/               hello_world/、custom_type/(find_package 或从源码构建)
│       ├── rust/              hello_world/(独立 cargo 工程)
│       ├── cli/                FileSource → C++ ScaleKernel → FileSink
│       ├── python/            hello_world/、async_pipeline/、realtime_pipeline/、opencv_pipeline/
│       └── {android,ios,harmonyos}/hello_world/   移动端集成示例
├── third_party/pybind11/      vendored git 子模块(仅用于构建 Python wheel)
├── cmake/                     engine.cmake · install-sdk.cmake · find_package 配置
├── docs/                      design.md(设计方案,权威文档,中文)· web/(文档站源码)
├── CHANGELOG.md               发布记录(crate · wheel · 原生 SDK 共用一个版本号)
├── CMakeLists.txt             顶层构建(驱动 cargo;C/C++ SDK + Python 扩展)
└── pyproject.toml             Python wheel(scikit-build-core → 同一份 CMake)
```

## 核心概念

| 概念 | 说明 |
|---|---|
| `Graph` | 一张计算图,由 YAML 描述;负责初始化、启动、关流、终止 |
| `Node` | 图中一个节点,持有一个算子实例 |
| `Kernel` | 算子 —— 用户编写的计算逻辑,实现 `Open/Process/Close` |
| `Edge/Port` | 边与端口,按名字连接上下游;边上是带时间戳的包队列 |
| `Packet` | 数据包 = 不可变共享的 payload + 时间戳 |
| `Contract` | 端口类型契约,算子在 `GetContract` 中声明 |
| `Poller/Observer` | 图输出拉/推；有界 Poller 支持阻塞、丢弃和仅保留最新值 |

具体类型契约会在建图期沿边检查:已知的 `I64 → F64` 连接直接报错;任一侧声明
`any` 时保留运行期逐包检查。算子实际输出也必须符合自身声明,不会因直接连接图输出而绕过。

## 快速开始

Rust —— 直接从 crates.io 装,**不需要 C++ 工具链**:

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

register_kernel::<Double>("Double")?;          // 建图前注册
let g = Graph::from_yaml(yaml)?;
```

发布出去的 crate 是**纯 Rust 引擎**；26 个官方 C++ kernels 是独立 CMake 组件，
core crate 永远不会编译它们。

如需对单个算子做单元测试，可使用 Rust 的 `KernelRunner`、
C++ 的 `lmflow::KernelRunner` 或 Python 的 `lmflow.KernelRunner`。它直接驱动
`get_contract`/`open`/`process`/`close`，不解析 Graph YAML，也不启动图执行器：

```python
runner = lmflow.KernelRunner("MyKernel", input_ports=1, output_ports=1)
runner.add_input(0, value, ts=7)
runner.process(7)
result = runner.try_next(0)
runner.close()
```

在本仓库里开发(引擎 crate 在 `lmflow/core`):

```bash
cd lmflow/core
cargo build     # 纯 Rust 引擎,不编任何 C++
cargo test      # 单测 + ABI 布局 + Rust 算子测试

# C++ kernels 通过仓库根 CMake 构建和测试：
cd ../..
cmake -B build
cmake --build build
ctest --test-dir build
```

Python:

```bash
pip install pylmflow                # 预编译 wheel(Linux manylinux / macOS)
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

Linux/macOS 的 wheel 还以可选插件形式包含全部 11 个 FFmpeg 音视频 C++ 算子
(`AudioCapture`、`AudioFileRead`、`AudioFileWrite`、`AudioDecode`、`AudioEncode`、
`VideoCapture`、`VideoFileRead`、`VideoFileWrite`、`VideoDecode`、`VideoEncode`、`MediaMux`)。
插件在导入时从宿主系统加载兼容的 **FFmpeg 7.x** 共享库；wheel 本身不包含 FFmpeg
二进制。如果 FFmpeg 缺失或不兼容，导入仍然成功，只是媒体算子不可用。可用
`lmflow.has_ffmpeg_kernels()` 检查是否可用，用
`lmflow.ffmpeg_kernel_load_error()` 查看诊断信息。非标准库目录可设置
`LMFLOW_FFMPEG_LIBRARY_DIR`；设置 `LMFLOW_DISABLE_FFMPEG_KERNELS=1` 可跳过插件加载。
Windows wheel 目前只带基础/图像算子。采集输入依赖操作系统设备和驱动(Linux 为
ALSA/V4L2，macOS 为 AVFoundation)。图示例见 `lmflow/examples/ffmpeg/`。

Python 算子侧 API 已在 `lmflow/python/lmflow/__init__.pyi` 中声明，IDE 和类型检查器可以发现
`Context.side_packet`、`Context.input_timestamp`、`Packet.timestamp` 等 pybind11 方法。
使用 `DelegatingExecutor` 的事件循环宿主可以调用 `Graph.pump_steps(max_steps)`，
以有界方式推进委托任务，避免无限循环调用 `Graph.pump_step()`。

> 只发布预编译 wheel —— 装不到匹配平台的 wheel 时,`pip install` 直接失败,而**不会**在你机器上编译源码。
> 想本地从源码构建,就带子模块克隆再装(需要 Rust 工具链 + CMake;Linux/macOS 还需要 FFmpeg 开发库):
>
> ```bash
> git clone --recursive https://github.com/laomou/lm-flow
> pip install ./lm-flow          # scikit-build-core 驱动 CMake → cargo + pybind11
> ```

算子长这样(C++,用糖层):

```cpp
class PassThroughKernel : public lmflow::Kernel {
 public:
  static void GetContract(lmflow::Contract& c) { c.InputSetAny(0); c.OutputSetAny(0); }
  lmflow::Status Process(lmflow::Context& cc) override {
    cc.Forward(0, 0);                      // 零拷贝直通
    return lmflow::Status::Ok();
  }
};
```

图长这样(YAML):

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

详细设计见 [`docs/design.md`](docs/design.md)。

## 命令行接口

`lmflow` 可执行文件支持校验图、运行自包含图，以及列出已注册算子：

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

CLI 位于独立的 `lmflow/cli` crate 中，因此 `lmflow/core` 保持为纯引擎库，不包含
CLI 专用依赖或 C++ 链接钩子。

`check-config` 会解析 YAML、展开 `include` 与子图，并校验端口、拓扑、队列策略和
执行器引用，但不会加载算子或启动工作线程。`run` 会完成同样的建图过程，启动全部
执行器并等待结束；配置错误或运行失败时返回非零状态。`kernels --json` 输出确定性的
排序 JSON，并标明每个算子的实现语言。

`check-config` 和 `run` 都支持在 `--` 后传入任务参数。YAML 标量可以引用 `${key}`，
包括 `input_ports: [${port}]` 这类流式序列：

```bash
lmflow run task.yaml -- input=numbers.txt output=doubled.txt factor=2
lmflow check-config task.yaml --json -- input=numbers.txt output=doubled.txt factor=2
```

整值占位符保留参数解析后的标量类型（`factor=2` 会变成整数）；嵌入占位符则插入原始
文本（如 `output-${name}.txt`）。参数值会单独解析为标量，并在文档解析完成后插入，
因此不能改变 YAML 结构。占位符缺失、键重复、键非法、参数未使用，以及在映射键中使用
占位符都会报错。替换也会应用于递归 include 的
YAML 文件，并且发生在相对 `options.path` 解析之前。

`run` 内置两个仅属于 CLI 的 Rust 算子，便于构建最小文件流水线：

- `FileSource`：逐行读取非空 `i64`，从输出端口 0 发射数据包。
- `FileSink`：从输入端口 0 消费 `i64`，每行写出一个值。

它们的 `options.path` 相对于任务 YAML 文件解析。JSON 模式下 stdout 只输出 JSON；引擎和算子日志
统一写 stderr。YAML 错误、未知算子、非法图和运行错误都会给出清晰诊断并非零退出。

需要让 CLI 包含捆绑的 C++ 算子时，在根 CMake 构建中启用 `LMFLOW_BUILD_CLI`。CLI 只内置
`FileSource`/`FileSink`，全部 26 个基础/图像 C++ 算子始终从可执行文件旁的 `kernels/` 加载。基础插件还提供用于编号图像文件的 `ImageSequenceRead`/`ImageSequenceWrite`，以及把任意 U8 图像或解码视频帧转成终端文本的 `ImageToAscii`。完整的 Source → transform → Sink
示例见 [`lmflow/examples/cli`](lmflow/examples/cli)：

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release \
  -DLMFLOW_BUILD_CLI=ON -DLMFLOW_BUILD_TESTS=OFF
cmake --build build
./lmflow/cli/target/release/lmflow \
  run lmflow/examples/cli/task.yaml --json
```

编辑器 schema 见 [`docs/lmflow-config.schema.json`](docs/lmflow-config.schema.json)。

## 原生 SDK(C / C++ / 移动端)

C/C++ 或移动端宿主不走 pip —— 直接用**头文件 + 库**。每个 tag 的 GitHub Release 会附带各平台的
`lmflow-<版本>-<平台>.tar.gz`(Linux x86_64/aarch64、macOS arm64、iOS arm64、Android arm64):

```text
lmflow-v0.4.1-linux-x86_64/
├── bin/lmflow          可执行 CLI（桌面归档）
├── bin/kernels/       liblmflow_cpp_plugin + 可选音视频插件
├── include/lmflow/   flow.h · flow.hpp · flow_platform_log.hpp
└── lib/       liblmflow_core.a · liblmflow_kernels.a · liblmflow.so
```

桌面归档从 `bin/kernels/liblmflow_cpp_plugin` 加载全部 26 个基础/图像 C++ 算子，`bin/lmflow` 只内置两个 Rust 文件适配器。FFmpeg 变体发布为 `lmflow-<版本>-linux-x86_64-ffmpeg.tar.gz` 和 `lmflow-<版本>-macos-arm64-ffmpeg.tar.gz`，额外在 `bin/kernels/` 安装全部 11 个音视频插件，同时保持 `bin/lmflow` 不依赖 FFmpeg。复制或移动归档时请保留可执行文件旁的该目录。归档不捆绑 FFmpeg；目标机器仍需安装 FFmpeg 5.1+ 动态库（例如 Debian/Ubuntu 执行 `sudo apt install ffmpeg`，macOS 执行 `brew install ffmpeg`）。

iOS 和 Android 归档只包含 SDK 库，不附带桌面 CLI。

```cmake
# 推荐：该 target 会跨平台保留全部静态算子注册对象。
find_package(lmflow REQUIRED)
target_link_libraries(my_host PRIVATE lmflow::kernels)
```

不使用 CMake 时，需要显式保留完整的 kernels archive：

```bash
g++ -std=c++17 -Iinclude my_host.cc \
  -Wl,--whole-archive lib/liblmflow_kernels.a -Wl,--no-whole-archive \
  lib/liblmflow_core.a -lpthread -ldl -lm -o my_host
```

本地自己构建原生 SDK：

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release \
  -DLMFLOW_BUILD_SHARED_LIBS=ON -DLMFLOW_BUILD_CLI=ON
cmake --build build
```

### 用 CMake 构建与消费

C++/原生侧的顶层构建是 CMake。Cargo 只构建纯 Rust core，CMake 始终把捆绑的基础/图像
C++ kernels 构建为已启用宿主的插件。原生 SDK 也可显式链接静态 `liblmflow_kernels.a`：

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release \
  -DLMFLOW_BUILD_SHARED_LIBS=ON \
  -DLMFLOW_BUILD_CLI=ON
cmake --build build
ctest --test-dir build                       # 原生测试 + CLI 冒烟测试
cmake --install build --prefix /opt/lmflow   # → headers + lib + bin/lmflow + CMake package
```

主要构建开关如下：

- `LMFLOW_BUILD_SHARED_LIBS=ON`（默认）：安装 `liblmflow_core.so` 和纯 core 的 `liblmflow.so`。
- `LMFLOW_BUILD_SHARED_LIBS=OFF`：静态目标由 `liblmflow_core.a` 与 `liblmflow_kernels.a` 组成。
- `LMFLOW_BUILD_CLI=ON`：构建并安装 `bin/lmflow`，内置 Rust `FileSource`/`FileSink`。全部 26 个基础/图像 C++ 算子始终构建为 `bin/kernels/liblmflow_cpp_plugin`，不再提供静态链接 CLI 模式。
- `LMFLOW_BUILD_PYTHON=ON`：构建 Python 扩展，始终从 `liblmflow_cpp_plugin` 加载捆绑的基础/图像算子。Python 要求 `LMFLOW_BUILD_SHARED_LIBS=ON`。
- `LMFLOW_BUILD_FFMPEG_PLUGINS=ON`（默认：`OFF`）：按已启用的宿主构建可选媒体算子插件。CLI 插件安装到 `bin/kernels/`；Python 插件安装到 `lmflow/kernels/` 并在运行时加载 FFmpeg 7.x。缺少 FFmpeg 7.x 开发文件时 CMake 只警告并跳过 Python 插件，基础扩展仍可构建。至少需要启用一种插件宿主。

CLI FFmpeg 插件需要 FFmpeg 5.1+ 作为目标平台外部依赖，通过 `pkg-config` 发现；启用前请安装 FFmpeg 开发包（包括 `libavdevice`）。Python 插件模式使用 FFmpeg 7.x 头文件编译，但不会把 FFmpeg 链入扩展或插件。需要静态捆绑算子注册的原生消费者可显式链接 `lmflow::kernels`；`lmflow::lmflow` 只包含 core。插件打包方式、音视频图与平台说明见 [FFmpeg 示例](lmflow/examples/ffmpeg/README.md)。

消费者按边界选择：

```cmake
find_package(lmflow REQUIRED)
target_link_libraries(my_app PRIVATE lmflow::kernels)    # core + 静态捆绑基础/图像算子
# target_link_libraries(my_app PRIVATE lmflow::lmflow)     # 仅 core
# target_link_libraries(my_app PRIVATE lmflow::core)       # 当前静态/动态纯 core
# target_link_libraries(my_app PRIVATE lmflow::core_static)
```

> Rust 开发者在 `lmflow/core` 里用 `cargo` 构建引擎，在 `lmflow/cli` 里构建命令行；Python 用户直接 `pip install pylmflow`(预编 wheel)。
> wheel 由 **scikit-build-core 驱动这同一份根 CMake**(`-DLMFLOW_BUILD_PYTHON=ON`)构建 —— 一份构建定义,而非三份。

C ABI 是唯一稳定接口(`lmflow/flow.h`)；`flow.hpp` 是可选的 C++ 算子糖层，`mat.hpp`
为 Rust 原生 `Mat` / `LMFlowMat` C ABI 提供轻量 RAII 封装，便于直接读写缓冲区。
`flow_platform_log.hpp` 一行把引擎日志接到平台日志系统。OpenCV 互转独立放在
`adapters/opencv`，显式启用后使用 `<lmflow/opencv.hpp>` 与 `lmflow::opencv`。

移动端集成示例:[`lmflow/examples/android/hello_world`](lmflow/examples/android/hello_world)(JNI)、[`lmflow/examples/ios/hello_world`](lmflow/examples/ios/hello_world)(Swift)、[`lmflow/examples/harmonyos/hello_world`](lmflow/examples/harmonyos/hello_world)(NAPI)。

异步生产宿主示例见[`lmflow/examples/python/async_pipeline`](lmflow/examples/python/async_pipeline),演示事件循环唤醒、typed output events、超时取消与优雅清理。

## 性能测试

性能测试按边界拆开，避免为了测 C++ 又让纯 Rust core 获得第二条 C++ 构建路径：

```bash
cd lmflow/core
cargo bench --bench dispatch    # 调度器/执行器派发成本
cargo bench --bench throughput  # Rust Input → Graph → Poller 端到端
cargo bench --bench packet      # Packet clone 与 CoW
```

完整 C/C++ SDK 和 Python/NumPy 绑定的基准、构建命令与指标解释见
[`lmflow/benchmarks/README.md`](lmflow/benchmarks/README.md)。CI 只编译这些基准，
不在共享 runner 上设置易受噪声影响的性能阈值。

## 文档

<https://laomou.github.io/lm-flow/> —— 一个站点,三端 API:

| 端 | 文档 | 来源 |
|---|---|---|
| Rust | [`/rust/`](https://laomou.github.io/lm-flow/rust/)(跟 `main`)· [docs.rs/lmflow](https://docs.rs/lmflow)(已发布版本) | `lmflow/core/src/` 的 doc 注释 |
| C / C++ | [`/cpp/`](https://laomou.github.io/lm-flow/cpp/) —— 手写指南 | `lmflow/include/lmflow/flow.h`,ABI 的权威定义 |
| Python | [`/python/`](https://laomou.github.io/lm-flow/python/) | `lmflow/python/lmflow/__init__.py` 的 docstring |

设计方案 —— 调度模型、时间戳与终止语义、锁序规则、决策记录 —— 是 [`docs/design.md`](docs/design.md)(中文,权威),同时渲染在 [`/design/`](https://laomou.github.io/lm-flow/design/)。

发布记录见 [`CHANGELOG.md`](CHANGELOG.md)。

站点由 [`.github/workflows/docs.yml`](.github/workflows/docs.yml) 在每次推 `main` 时构建部署;手写页面的源码在 [`docs/web/`](docs/web)。本地预览:

```bash
pip install pdoc                                    # 顺带带来 markdown2 + pygments
cargo doc --no-deps --manifest-path lmflow/core/Cargo.toml
python docs/web/build.py site
cp -R lmflow/core/target/doc/. site/rust/ && rm -f site/rust/.lock
python -m pdoc lmflow -o site/python                # 需先 `pip install .`
python -m http.server -d site 8000
```
