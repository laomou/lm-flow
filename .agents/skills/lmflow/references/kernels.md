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
| `ImageSequenceRead` | Read numbered PNG/JPEG files; requires one `%d`/`%06d` placeholder in `pattern`. |
| `ImageSequenceWrite` | Write numbered PNG/JPEG files and create parent directories. |
| `ImageToAscii` | Convert any packed U8 grayscale/HWC image or video frame to one `STRING` packet. |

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
| `MediaMux` | Stream-copy encoded video and audio `BYTES` inputs into one MP4 `BYTES` packet at close. |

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
file by the CLI. Other kernel paths, including `ImageRead`,
`ImageWrite`, `ImageSequenceRead`, `ImageSequenceWrite`, and FFmpeg file
kernels, are used as written; prefer absolute paths when the working
directory is uncertain.

### Numbered image sequence

```yaml
nodes:
  - name: read
    kernel: ImageSequenceRead
    output_ports: [image]
    options:
      pattern: frames/frame_%04d.png
      start: 0
      step: 1
      count: 3

  - name: write
    kernel: ImageSequenceWrite
    input_ports: [image]
    options:
      pattern: out/copy_%04d.png
      start: 0
      step: 1
```

With `count: 0`, `ImageSequenceRead` stops at the first missing file after at
least one successful read. An explicit positive count fails if a requested
file is missing. `ImageSequenceWrite` creates parent directories.

### Generic frame-to-ASCII

`ImageToAscii` accepts the same packed U8 grayscale `[h, w]` or HWC
`[h, w, channels]` buffers as the image kernels, including RGB24 frames from
`VideoDecode`. Use a host poller because the CLI has no built-in `STRING`
file sink:

```python
import lmflow
import numpy as np

graph = lmflow.Graph.from_yaml("""
nodes:
  - name: ascii
    kernel: ImageToAscii
    input_ports: [frame]
    output_ports: [text]
    options: {width: 40}
input_ports: [frame]
output_ports: [text]
""")
poller = graph.add_poller("text")
graph.start()
frame = np.zeros((12, 20, 3), dtype=np.uint8)
graph.send("frame", frame, ts=0)
graph.close_all_inputs()
print(poller.next(timeout=5.0).as_str())
graph.wait_done(timeout=5.0)
graph.close()
```

### Mux encoded audio and video

```yaml
nodes:
  - name: video_read
    kernel: VideoFileRead
    output_ports: [video_bytes]
    options: {path: input.mp4}

  - name: audio_read
    kernel: AudioFileRead
    output_ports: [audio_bytes]
    options: {path: input.mp3}

  - name: mux
    kernel: MediaMux
    input_ports: [video_bytes, audio_bytes]
    output_ports: [muxed]
    options: {format: mp4}

  - name: write
    kernel: VideoFileWrite
    input_ports: [muxed]
    options: {path: output.mp4}
```

`MediaMux` stream-copies without re-encoding and requires both non-empty
inputs.

## Choosing a kernel

- Use `FileSource`/`FileSink` for line-oriented integer pipelines.
- Use `RangeSourceKernel` for synthetic finite integer streams.
- Use `ScaleKernel` for `i64` multiplication; use `AddScalarKernel` or
  `MultiplyScalarKernel` for `f32` buffers.
- Use `SplitKernel` for fan-out and `ZipKernel` for timestamp-aligned addition.
- Use `SinkKernel` when output should be discarded.
- Use image kernels for `BUFFER` image data; do not connect them directly to
  `FileSource`/`FileSink` because those kernels exchange `i64`.
- Use `ImageSequenceRead`/`ImageSequenceWrite` for numbered image files.
- Use `ImageToAscii` for terminal previews of images or decoded video frames.
- Use `MediaMux` to combine already-encoded audio and video without re-encoding.
- Inspect `lmflow check-config graph.yaml --json` for port and policy mistakes
  before running.
