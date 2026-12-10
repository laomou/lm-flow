# LMFlow CLI usage

## Commands

```text
lmflow check-config <graph.yaml> [--json|--dot] [-- <key=value>...]
lmflow run <graph.yaml> [--json] [-- <key=value>...]
lmflow kernels [--json]
lmflow --help | --version
```

- `check-config` parses YAML, applies task parameters, resolves `include`,
  expands subgraphs, and validates the graph plan. It does not load kernels or
  start worker threads.
- `run` builds and executes a self-contained graph, waits for completion, and
  exits nonzero on configuration or runtime failure.
- `kernels --json` lists the kernels registered in the current executable.
- `--dot` is available only for `check-config` and emits Graphviz DOT.

Exit codes: `0` success, `1` configuration/runtime failure, `2` usage error,
`130` interrupted.

## Validation workflow

```bash
lmflow check-config graph.yaml --json
lmflow check-config graph.yaml --dot
lmflow check-config graph.yaml --json -- input=input.txt output=output.txt
```

Successful JSON includes `ok`, `path`, `nodes`, `diagnostics`, `executors`,
`graph_inputs`, `graph_outputs`, `edges`, `subgraphs_expanded`, and `stats`.
Each node entry reports its name, kernel/type, executor, inputs, outputs, input
policy, max-in-flight value, rate, and input queue size.

Error JSON has this shape:

```json
{
  "ok": false,
  "path": "graph.yaml",
  "diagnostics": [
    { "code": "invalid_arg", "message": "..." }
  ]
}
```

Treat a successful exit as necessary but not sufficient: inspect `diagnostics`
for warnings such as queue-capacity risks.

## Run workflow

```bash
lmflow run graph.yaml
lmflow run graph.yaml --json
lmflow run task.yaml --json -- input=numbers.txt output=doubled.txt factor=2
```

`run` requires at least one node and rejects top-level graph `input_ports` or
`output_ports`. For host-driven graphs, use `check-config` or drive the graph
through an SDK instead.

Successful run JSON includes:

```json
{
  "ok": true,
  "path": "graph.yaml",
  "nodes": 3,
  "elapsed_ms": 12,
  "counters": {
    "FileSource.records": 3,
    "FileSink.records": 3
  }
}
```

JSON is written only to stdout. Engine and kernel logs go to stderr, which keeps
stdout suitable for scripts and CI.

## Task parameters

Use `${key}` in YAML scalar values and pass `key=value` arguments after `--`:

```yaml
nodes:
  - name: source
    kernel: FileSource
    output_ports: [values]
    options:
      path: ${input}

  - name: scale
    kernel: ScaleKernel
    input_ports: [values]
    output_ports: [scaled]
    options:
      factor: ${factor}

  - name: sink
    kernel: FileSink
    input_ports: [scaled]
    options:
      path: ${output}
```

```bash
lmflow run task.yaml --json -- input=numbers.txt output=doubled.txt factor=2
```

Parameter rules:

- Keys match `[A-Za-z_][A-Za-z0-9_]*`.
- Every task argument must use `key=value`.
- Missing placeholders, duplicate keys, invalid keys, unused parameters, and
  placeholders in mapping keys are errors.
- A whole-value placeholder preserves the parameter's parsed YAML scalar type.
  For example, `factor=2` becomes an integer and `enabled=true` becomes a
  boolean.
- Embedded placeholders insert raw text: `output-${name}.txt`.
- Substitution applies to recursively included YAML files and happens before
  relative `FileSource`/`FileSink` paths are resolved.
- Parameters cannot change YAML structure; sequences and mappings are parsed as
  strings when supplied as whole-value parameters.

## FileSource and FileSink

`FileSource`:

- Requires a non-empty string `options.path`.
- Reads one signed 64-bit integer per non-blank line.
- Emits packets on output port 0.
- Reports progress through the `FileSource.records` counter.

`FileSink`:

- Requires a non-empty string `options.path`.
- Consumes signed 64-bit integers on input port 0.
- Writes one value per line, creating or truncating the output file.
- Reports progress through the `FileSink.records` counter.

Relative paths are resolved against the graph YAML file's directory, not the
current working directory.

## Debugging checklist

1. Run `lmflow check-config graph.yaml --json` and inspect all diagnostics.
2. Run `lmflow kernels --json` when a kernel is unknown.
3. Check that every edge name has exactly one producer.
4. Check that `run` graphs have no graph-level input/output ports.
5. Check parameter names and ensure every supplied parameter is used.
6. Check relative file paths against the YAML file location.
7. Inspect counters and output files after `run`.
8. If a multi-input node stalls, review its `input_policy` and timestamps.
