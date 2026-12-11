# Image sequence and ASCII examples

## Numbered image sequence

[`image_sequence.yaml`](image_sequence.yaml) reads numbered PNG/JPEG files with
`ImageSequenceRead` and writes them with `ImageSequenceWrite`. Both kernels use a
printf-style pattern containing exactly one integer placeholder such as
`frame_%04d.png` or `frame_%d.png`.

```bash
lmflow run lmflow/examples/cv/image_sequence.yaml --json -- \
  input_pattern='frames/frame_%04d.png' output_pattern='out/copy_%04d.png' \
  start=0 step=1 count=3 output_start=0 output_step=1
```

With `count: 0`, the reader stops at the first missing file after at least one
successful read. An explicit positive `count` fails if a requested file is
missing. Parent directories for output files are created automatically.

Only `FileSource` and `FileSink` resolve relative paths against the task YAML.
Image sequence paths are resolved against the process working directory, so use
absolute paths when the working directory is uncertain.

## Generic frame-to-ASCII conversion

[`image_to_ascii.py`](image_to_ascii.py) drives `ImageToAscii` from a Python host.
The kernel accepts any packed U8 two-dimensional grayscale or three-dimensional
HWC buffer, so the same node works for still images and decoded video frames.
It emits one `STRING` packet per input frame and preserves the frame timestamp.

The CLI has no built-in string file sink, so ASCII output is intentionally shown
through a Python poller rather than as a self-contained `lmflow run` graph.
