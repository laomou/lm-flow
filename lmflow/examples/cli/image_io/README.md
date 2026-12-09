# OpenCV image I/O CLI example

This graph reads an image, encodes it to PNG bytes, decodes those bytes, and writes
the result with the four optional OpenCV kernels:

```text
ImReadKernel → ImEncodeKernel → ImDecodeKernel → ImWriteKernel
```

The kernels are registered only when CMake configures with
`LMFLOW_BUILD_OPENCV_ADAPTER=ON`. OpenCV development files must include the
`core` and `imgcodecs` components.

Build a CLI containing the image kernels from the repository root:

```sh
cmake -S . -B build-opencv -DCMAKE_BUILD_TYPE=Release \
  -DLMFLOW_BUILD_CLI=ON -DLMFLOW_BUILD_TESTS=OFF \
  -DLMFLOW_BUILD_OPENCV_ADAPTER=ON
cmake --build build-opencv --target lmflow_cli
```

A tiny sample `input.png` is included beside `task.yaml`. Run the graph:

```sh
./lmflow/cli/target/release/lmflow \
  run lmflow/examples/cli/image_io/task.yaml --json
```

You can replace `input.png` with any OpenCV-readable image. The decoded image is
written to `lmflow/examples/cli/image_io/output.png`.
`ImReadKernel` and `ImWriteKernel` resolve `options.path` relative to the task
file, so the command works from any current directory.

## Options

| Kernel | Contract | Options |
|---|---|---|
| `ImReadKernel` | Source → `BUFFER` | Required `path`; optional `flags` (default `cv::IMREAD_COLOR`) |
| `ImEncodeKernel` | `BUFFER` → `BYTES` | Required `ext` (leading dot optional); optional integer-array `params` |
| `ImDecodeKernel` | `BYTES` → `BUFFER` | Optional `flags` (default `cv::IMREAD_COLOR`) |
| `ImWriteKernel` | `BUFFER` → Sink | Required `path`; optional integer-array `params` |

`params` are forwarded to `cv::imencode` or `cv::imwrite`. The encode/decode
transforms preserve packet timestamps and metadata. Use `lmflow kernels --json`
to confirm that all four kernels are present.
