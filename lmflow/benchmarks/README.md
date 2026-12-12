# Performance benchmarks

The benchmark suites are separated by responsibility so the pure Rust core does
not acquire a C++ build path.

## Pure Rust engine

Run from `lmflow/core`:

```sh
cargo bench --bench dispatch
cargo bench --bench throughput
cargo bench --bench packet
```

- `dispatch`: scheduler and executor dispatch cost without Poller overhead.
- `throughput`: public Rust `Input -> Graph -> Poller` throughput and large-payload
  zero-copy forwarding.
- `packet`: reference-counted clone and copy-on-write cost by payload size.

Criterion reports are written to `lmflow/core/target/criterion/`.

## Complete native SDK

The native benchmark explicitly links `lmflow::kernels` because `lmflow::lmflow` is
core-only. It is disabled by default:

```sh
cmake -S . -B build-bench \
  -DCMAKE_BUILD_TYPE=Release \
  -DLMFLOW_BUILD_TESTS=OFF \
  -DLMFLOW_BUILD_BENCHMARKS=ON
cmake --build build-bench --target lmflow_native_throughput --parallel
./build-bench/lmflow/benchmarks/lmflow_native_throughput 10000
```

It covers C ABI round trips, large-buffer forwarding, the payload-dependent
cost of `InvertKernel`, and the allocation-plus-zero-fill cost of
`lmflow_packet_new_buffer` for a 3072×4096×3 F16 buffer (about 75.5 MB). The allocation case
exists to measure Issue #95 before introducing any unsafe/uninitialised API.

It also measures `lmflow_packet_new_buffer_uninit` from inside a kernel callback with the
Graph buffer pool disabled, capped below one 75.5 MB allocation, and capped at 256 MiB. Each
iteration fully overwrites the buffer before releasing it, matching the API contract and exposing
the allocation/free cost seen by full-frame image kernels.

## Python binding

Build or install the wheel, then run:

```sh
python lmflow/benchmarks/python_throughput.py --iterations 5000
```

This measures the public Python API, including Python/NumPy packet conversion.
Compare it with the native benchmark to estimate binding and conversion overhead.

Both host benchmarks also support a machine-readable output mode:

```sh
./build-bench/lmflow/benchmarks/lmflow_native_throughput 10000 --json
python lmflow/benchmarks/python_throughput.py --iterations 5000 --json
```

The JSON document uses the same top-level shape (`language`, `results`) and
fields (`name`, `iterations`, `payload_bytes`, `packets_per_second`,
`nanoseconds_per_packet`, and optional `mib_per_second`). This makes results
easy to archive or compare without scraping human-formatted text. Rust
Criterion remains the source of truth for statistical confidence intervals.

To compare two archived host reports, use the standard-library helper:

```sh
python lmflow/benchmarks/compare_reports.py baseline.json candidate.json
```

Results are matched by benchmark `name`; the output reports added, removed, or
changed cases and percentage deltas for throughput, latency, and (when present)
payload bandwidth. A zero baseline is reported as `null` rather than silently
inventing a percentage.

Benchmarks are intentionally not CI pass/fail gates: hosted-runner timing is too
noisy for reliable regression thresholds. CI compiles the benchmark targets; use
repeatable dedicated hardware for performance comparisons.

## Repeatable runs and archived reports

A single process run is useful for smoke testing, but it is not a reliable comparison.
Use the repeat runner to discard a fresh-process warmup, collect multiple independent
samples, and save both the raw measurements and robust summaries:

```sh
python lmflow/benchmarks/repeat_benchmark.py \
  --samples 7 --warmup-runs 1 --output reports/native.json -- \
  ./build-bench/lmflow/benchmarks/lmflow_native_throughput 10000 --json

python lmflow/benchmarks/repeat_benchmark.py \
  --samples 7 --warmup-runs 1 --output reports/opencl.json -- \
  ./build-opencl/lmflow/adapters/opencl/lmflow_opencl_bench --json
```

The runner validates that every sample contains the same benchmark names and
language. Each result reports the median for numeric measurements, median absolute
deviation (MAD), min/max, and every raw sample. The report also records the exact
command, source commit when available, host OS/architecture/CPU/Python fingerprint,
and per-run device metadata (including software-device flags where the benchmark
provides them). The raw values remain available; the median is not a replacement
for inspecting variance or checking thermal/power state.

Run the runner's unit tests with:

```sh
python lmflow/benchmarks/test_compare_reports.py
python lmflow/benchmarks/test_repeat_benchmark.py
```

For comparisons, `compare_reports.py` continues to use the aggregated median
fields, so the existing baseline/candidate workflow works with repeat-run reports.
Use the same device, driver/runtime, power mode, build type, benchmark command,
payload sizes, and iteration counts for both reports. Do not compare GPU dispatch
enqueue/submit time with GPU execution time; each backend benchmark labels these
as separate measurements.
