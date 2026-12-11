---
name: lmflow
description: Use LMFlow to author, validate, run, and debug dataflow graphs with the lmflow CLI. Use when a task involves LMFlow graph YAML, FileSource/FileSink, ScaleKernel or other bundled kernels, task parameters, graph ports, executors, input policies, subgraphs, feedback edges, or CLI JSON output. Download LMFlow from https://github.com/laomou/lmflow/releases.
---

# LMFlow usage

LMFlow is a dataflow-graph engine. A graph YAML file declares kernels, ports,
executors, and scheduling policies. The `lmflow` CLI validates graphs, runs
self-contained graphs, and lists available kernels.

Download LMFlow from <https://github.com/laomou/lmflow/releases>.

This skill covers **usage only**. Do not add installers, download automation,
release validation, source builds, or bundled binaries unless the user explicitly
asks for that work.

## Preflight

```bash
lmflow --version
lmflow kernels --json
lmflow --help
```

Use `lmflow kernels --json` as the source of truth for kernels available in the
current executable. A minimal CLI may expose only `FileSource` and `FileSink`.
CLI-enabled distributions load the bundled C++ kernels from a `kernels/`
directory beside the executable; if that directory is missing, only the built-in
Rust file adapters remain available.

## Standard workflow

1. Read the graph YAML and identify its source, transforms, and sink.
2. Validate structure and topology without running it:

   ```bash
   lmflow check-config graph.yaml --json
   ```

3. Fix reported diagnostics. `check-config` expands includes/subgraphs and checks
   ports, cycles, executors, and queue policies, but does not load kernels or
   start worker threads.
4. Run a self-contained graph:

   ```bash
   lmflow run graph.yaml --json
   ```

5. Verify the JSON summary, counters, and output files. JSON is written to
   stdout; engine and kernel logs go to stderr.

`run` requires a self-contained graph: top-level `input_ports` and `output_ports`
must be empty. Host-driven graphs with graph-level ports are valid for
`check-config`, but cannot be executed by the CLI.

## CLI quick reference

```text
lmflow check-config <graph.yaml> [--json|--dot] [-- <key=value>...]
lmflow run <graph.yaml> [--json] [-- <key=value>...]
lmflow kernels [--json]
lmflow --help | --version
```

Exit codes: `0` success, `1` configuration/runtime failure, `2` usage error,
`130` interrupted.

### Task parameters

YAML scalar values may reference `${key}`. Pass parameters after `--`:

```bash
lmflow run task.yaml --json -- input=numbers.txt output=doubled.txt factor=2
```

Rules:

- Parameter keys match `[A-Za-z_][A-Za-z0-9_]*`.
- Each argument must be `key=value`; duplicate keys are errors.
- A whole-value placeholder preserves the parsed scalar type:
  `factor: ${factor}` with `factor=2` becomes an integer.
- Embedded placeholders insert raw text: `output-${name}.txt`.
- Missing placeholders, unused parameters, invalid keys, and placeholders in
  mapping keys are errors.
- Substitution also applies to included YAML files and happens before relative
  `FileSource`/`FileSink` path resolution.

### File pipelines

`FileSource` reads one `i64` per non-blank line from `options.path` and emits on
output port 0. `FileSink` consumes `i64` values on input port 0 and writes one
value per line to `options.path`. Relative paths are resolved against the graph
YAML file.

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

```bash
lmflow check-config task.yaml --json
lmflow run task.yaml --json
```

## Graph authoring essentials

- Nodes are declared under `nodes`; each node has a unique `name` and uses a
  registered `kernel`, a subgraph `type`, or an inline `block`.
- Edges are implicit: an upstream `output_ports` name and a downstream
  `input_ports` name create an edge. Each edge name must have exactly one
  producer.
- Flat port indices follow YAML declaration order.
- A node with `max_in_flight > 1` needs an executor with more than one thread.
  Safe Rust kernels require `max_in_flight: 1`.
- Top-level `executors` can define `ThreadPoolExecutor` or
  `DelegatingExecutor`; nodes select one with `executor`.
- Input policies: `sync` (default), `immediate`, `fixed_size`, `sync_set`, and
  `batch`. Use `fixed_size` only when dropping the oldest packet is acceptable.
- `include` merges subgraph definitions from other YAML files. Paths are relative
  to the including file.
- `back_edges` marks feedback inputs. Feedback ports do not trigger execution,
  participate in timestamp alignment, or affect termination; the node still
  needs at least one forward input.

Read [references/graph.md](references/graph.md) when editing topology or
scheduling behavior.

## Common failure modes

- **Unknown kernel:** run `lmflow kernels --json`; the current executable does not
  register that kernel.
- **Host-driven graph rejected by `run`:** remove graph-level `input_ports` and
  `output_ports`, add `FileSource`/`FileSink`, or use `check-config` only.
- **Missing or multiple producer:** make edge names match exactly and ensure one
  producer per name.
- **Cycle:** remove the cycle or mark the feedback input in `back_edges`.
- **Zero-input non-source node spins or fails validation:** add a real forward
  input or use a source kernel.
- **Parameter error:** check missing, duplicate, invalid, or unused parameters and
  avoid placeholders in mapping keys.
- **Output not where expected:** `FileSource`/`FileSink` relative paths are based
  on the YAML file, not the shell working directory.

## References

- [CLI and task parameters](references/cli.md)
- [Graph configuration and scheduling](references/graph.md)
- [Bundled kernels and recipes](references/kernels.md)
