# LMFlow bundled kernels

Always confirm availability in the current executable:

```bash
lmflow kernels --json
```

A CLI-enabled distribution loads the bundled C++ kernels below from a
`kernels/` directory beside the executable. The CLI also registers `FileSource`
and `FileSink` as built-in Rust adapters. Optional FFmpeg audio/video kernels are
listed separately and require an FFmpeg plugin pack. Kernel names are
case-sensitive.

## Kernel catalog

### Scalar and stream kernels

| Kernel | Purpose |
|---|---|
| `FileSource` | Read one `i64` per non-blank line. |
| `FileSink` | Write one `i64` per line. |
| `RangeSourceKernel` | Emit `0..count-1` as `i64`; default `count: 10`. |
| `ScaleKernel` | Multiply an `i64` by `options.factor`; default `1`. |
| `AddScalarKernel` | Add `options.scalar` to a contiguous CPU `f32` buffer. |
| `MultiplyScalarKernel` | Multiply a contiguous CPU `f32` buffer by `options.scalar`. |
| `ClampKernel` | Clamp a numeric buffer with optional `min`/`max`. |
| `CastKernel` | Cast buffer dtype. |
| `AffineKernel` | Apply an affine transform to buffer values. |
| `InvertKernel` | Invert supported image/buffer values. |
| `PassThroughKernel` | Forward packets without copying. |
| `SplitKernel` | Fan one input out to multiple outputs. |
| `ZipKernel` | Add two timestamp-aligned `i64` inputs and emit their sum. |
| `SumKernel` | Accumulate `i64` inputs and emit the total at stream close. |
| `FilterKernel` | Conditionally filter `i64` values. |
| `ReduceKernel` | Reduce a buffer to an `f64` result. |
| `MuxKernel` | Select one data input using an `i64` control input. |
| `SinkKernel` | Consume packets without producing output. |

### Image kernels

| Kernel | Purpose |
|---|---|
| `ImageRead` | Decode an image into a `BUFFER`; supports source mode with `options.path`. |
| `ImageWrite` | Encode a `BUFFER` to `.png`, `.jpg`, or `.jpeg`. |
| `ImageEncode` | Encode an image buffer into `BYTES`. |
| `ImageDecode` | Decode `BYTES` into an image `BUFFER`. |
| `ResizeKernel` | Resize with required `width` and `height`; optional `interpolation: nearest`. |
| `CropKernel` | Crop with required `width`/`height` and optional `x`/`y` (default `0`). |
| `FlipKernel` | Flip with `axis: horizontal` (default) or `vertical`. |

### Optional FFmpeg audio/video kernels

Install an FFmpeg-enabled release, or build with `LMFLOW_BUILD_FFMPEG_PLUGINS=ON`
after installing the target-platform FFmpeg development libraries. CLI media
kernels load as plugins; Python wheels load compatible host FFmpeg 7.x libraries
at runtime and skip media kernels when unavailable. Confirm the names with
`lmflow kernels --json`.

| Kernel | Purpose |
|---|---|
| `AudioCapture` | Capture platform microphone input as interleaved `f32` PCM. |
| `AudioFileRead` | Read an audio file into one `BYTES` packet. |
| `AudioFileWrite` | Write encoded audio `BYTES` packets to a file. |
| `AudioDecode` | Decode MP3 or WAV `BYTES` to interleaved `f32` PCM; set `format: mp3` or `format: wav`. |
| `AudioEncode` | Encode PCM to MP3 or WAV `BYTES` at stream close; set `format: mp3` or `format: wav`. |
| `VideoCapture` | Capture platform camera input as RGB24 `BUFFER` packets. |
| `VideoFileRead` | Read a video file into one `BYTES` packet. |
| `VideoFileWrite` | Write encoded video `BYTES` packets to a file. |
| `VideoDecode` | Decode H.264 or H.265 `BYTES` to RGB24 `BUFFER` packets; set `format: h264` or `format: h265`. |
| `VideoEncode` | Encode RGB24 frames to H.264 or H.265 MP4 `BYTES` at stream close; set `format: h264` or `format: h265`. |

See `lmflow/examples/ffmpeg/README.md` for options, packet metadata, platform
capture defaults, and memory/cancellation limitations. Audio and video file
paths are relative to the process working directory, not the YAML file.

## Recipes

### Integer file transform

```yaml
nodes:
  - name: source
    kernel: FileSource
    output_ports: [values]
    options: { path: input.txt }

  - name: scale
    kernel: ScaleKernel
    input_ports: [values]
    output_ports: [scaled]
    options: { factor: 3 }

  - name: sink
    kernel: FileSink
    input_ports: [scaled]
    options: { path: output.txt }
```

### Synthetic source to file

```yaml
nodes:
  - name: range
    kernel: RangeSourceKernel
    output_ports: [values]
    options: { count: 5 }

  - name: scale
    kernel: ScaleKernel
    input_ports: [values]
    output_ports: [scaled]
    options: { factor: 2 }

  - name: sink
    kernel: FileSink
    input_ports: [scaled]
    options: { path: output.txt }
```

This writes `0`, `2`, `4`, `6`, `8`, one per line.

### Fan-out

```yaml
nodes:
  - name: source
    kernel: FileSource
    output_ports: [values]
    options: { path: input.txt }

  - name: split
    kernel: SplitKernel
    input_ports: [values]
    output_ports: [left, right]

  - name: left_sink
    kernel: FileSink
    input_ports: [left]
    options: { path: left.txt }

  - name: right_sink
    kernel: FileSink
    input_ports: [right]
    options: { path: right.txt }
```

### Add two aligned streams

```yaml
nodes:
  - name: left
    kernel: FileSource
    output_ports: [left_values]
    options: { path: left.txt }

  - name: right
    kernel: FileSource
    output_ports: [right_values]
    options: { path: right.txt }

  - name: zip
    kernel: ZipKernel
    input_ports: [left_values, right_values]
    output_ports: [sum]

  - name: sink
    kernel: FileSink
    input_ports: [sum]
    options: { path: sums.txt }
```

Keep the default `sync` input policy so pairs are timestamp-aligned.

### Sum a stream

```yaml
nodes:
  - name: source
    kernel: FileSource
    output_ports: [values]
    options: { path: input.txt }

  - name: sum
    kernel: SumKernel
    input_ports: [values]
    output_ports: [total]

  - name: sink
    kernel: FileSink
    input_ports: [total]
    options: { path: total.txt }
```

`SumKernel` emits its result when the input stream closes.

### Image resize and write

```yaml
nodes:
  - name: read
    kernel: ImageRead
    output_ports: [image]
    options:
      path: input.png
      color_order: rgb

  - name: resize
    kernel: ResizeKernel
    input_ports: [image]
    output_ports: [resized]
    options:
      width: 640
      height: 480
      interpolation: nearest

  - name: write
    kernel: ImageWrite
    input_ports: [resized]
    output_ports: [written]
    options:
      path: output.png
      color_order: rgb
      quality: 90
```

Only `FileSource` and `FileSink` paths are rewritten relative to the YAML
file by the CLI. Other kernel paths, including `ImageRead` and
`ImageWrite`, are used as written; prefer absolute paths when the working
directory is uncertain.

## Choosing a kernel

- Use `FileSource`/`FileSink` for line-oriented integer pipelines.
- Use `RangeSourceKernel` for synthetic finite integer streams.
- Use `ScaleKernel` for `i64` multiplication; use `AddScalarKernel` or
  `MultiplyScalarKernel` for `f32` buffers.
- Use `SplitKernel` for fan-out and `ZipKernel` for timestamp-aligned addition.
- Use `SinkKernel` when output should be discarded.
- Use image kernels for `BUFFER` image data; do not connect them directly to
  `FileSource`/`FileSink` because those kernels exchange `i64`.
- Inspect `lmflow check-config graph.yaml --json` for port and policy mistakes
  before running.
