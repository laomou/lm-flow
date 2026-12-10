# LMFlow graph configuration

## Minimal self-contained graph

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

Top-level `input_ports` and `output_ports` are for host-driven graphs. The CLI
`run` command rejects them; use `check-config` for those graphs.

## Top-level fields

| Field | Purpose |
|---|---|
| `include` | Subgraph library files to merge; paths are relative to the including YAML. |
| `executors` | Named executor definitions. |
| `nodes` | Graph nodes in declaration order. |
| `subgraphs` | Reusable subgraph definitions. |
| `input_ports` | Graph-level inputs for host-driven graphs. |
| `output_ports` | Graph-level outputs for host-driven graphs. |
| `max_queue_size` | Soft queue-depth watermark for graph inputs and internal edges (default 100); warns but does not block producers. |
| `max_queued_packets` | Global in-flight packet budget applied at graph inputs; default `0` means unlimited. |
| `watchdog_ms` | Slow kernel-callback warning threshold; logs a warning after a callback exceeds it and does not interrupt the callback. `0` disables it. |
| `buffer_pool_max_bytes` | Buffer allocation pool limit in bytes; `0` disables the pool. |
| `stats` | `off`, `basic`, or `full`. |
| `stats_timing` | Enable timing statistics. |
| `trace_capacity` | Trace ring capacity. |

## Node fields

| Field | Purpose |
|---|---|
| `name` | Unique node name. |
| `kernel` | Registered kernel name. |
| `type` | Subgraph type name; mutually exclusive with `kernel`. |
| `block` | Inline composite block nodes. |
| `input_ports` | Input edge names in declaration order. |
| `output_ports` | Output edge names in declaration order. |
| `executor` | Named executor; defaults to the default pool. |
| `max_in_flight` | Maximum concurrent calls for the node. |
| `options` | Kernel-specific option mapping. |
| `input_policy` | How inputs are grouped into processing calls. |
| `input_queues` | Queue capacity overrides. |
| `back_edges` | Input names that carry latest-value feedback. |
| `on_error` | `abort` or `skip`. |
| `rate` | Optional processing rate limit. |

## Edges and ports

Edges are implicit. An upstream `output_ports` entry and a downstream
`input_ports` entry with the same name form an edge.

```yaml
nodes:
  - name: producer
    kernel: RangeSourceKernel
    output_ports: [values]

  - name: consumer
    kernel: ScaleKernel
    input_ports: [values]
    output_ports: [scaled]
```

Rules:

- Every referenced input edge needs a producer.
- Every edge name has exactly one producer.
- Graph input names cannot collide with node output names.
- Flat input/output indices follow YAML declaration order.
- Port tags use uppercase letters, digits, and underscores; `:` separates tag
  and optional index, for example `VIDEO:cam0` or `MASK:0:m0`.

## Executors

```yaml
executors:
  - name: workers
    type: ThreadPoolExecutor
    num_threads: 4

nodes:
  - name: scale
    kernel: ScaleKernel
    executor: workers
    input_ports: [values]
    output_ports: [scaled]
    max_in_flight: 2
```

- `ThreadPoolExecutor` owns worker threads.
- `DelegatingExecutor` lets the host drive execution.
- A node with `max_in_flight > 1` requires an executor with more than one
  thread.
- Safe Rust kernels require `max_in_flight: 1`.
- Source kernels should use cooperative waiting or `rate` when sharing a
  thread pool; a blocking source can starve the pool.

## Input policies

`input_policy` controls how multiple inputs become one processing call.

| Type | Behavior |
|---|---|
| `sync` | Default. Wait for all inputs and align by timestamp. |
| `immediate` | Each input can trigger independently. |
| `fixed_size` | Bounded queue; drop the oldest packet when full. |
| `sync_set` | Partition inputs into groups; any ready group triggers. |
| `batch` | Collect aligned tuples into batches; flush the remainder at end of stream. |

Examples:

```yaml
input_policy: { type: fixed_size, capacity: 2 }
```

```yaml
input_policy:
  type: sync_set
  sets: [[left, right], [imu]]
```

```yaml
input_policy: { type: batch, capacity: 8 }
```

Important details:

- `fixed_size` is intentionally lossy. Dropped packets are counted and a warning
  is emitted.
- `sync_set` must partition every non-feedback input exactly once.
- `batch` capacity counts aligned tuples, not packets per port.
- A single forward input's effective queue capacity must be at least the batch
  size; otherwise graph construction fails.
- Feedback ports are excluded from `sync_set` and timestamp alignment.

## Includes and subgraphs

A subgraph library file:

```yaml
# lib.yaml
subgraphs:
  Scale:
    nodes:
      - name: scale
        kernel: ScaleKernel
        input_ports: [in]
        output_ports: [out]
        options: { factor: 2 }
    input_ports: [in]
    output_ports: [out]
```

Use it from another file:

```yaml
include: [lib.yaml]

nodes:
  - name: source
    kernel: FileSource
    output_ports: [values]
    options: { path: input.txt }

  - name: scaled
    type: Scale
    input_ports: [values]
    output_ports: [scaled]

  - name: sink
    kernel: FileSink
    input_ports: [scaled]
    options: { path: output.txt }
```

Rules:

- `include` merges only `subgraphs` from the included file.
- Include paths are relative to the including file and may be recursive.
- Duplicate subgraph names are errors; including the same file repeatedly is
  deduplicated.
- Subgraph boundary ports are remapped by position.
- Expanded internal node and edge names are namespaced as `parent/inner`.
- `kernel` and `type` are mutually exclusive.
- Unknown subgraph names, boundary-count mismatches, and recursive subgraph
  cycles are errors.

## Feedback edges

Use `back_edges` to legalize a feedback cycle. `FeedbackAddKernel` is an example
kernel and may not be registered in your executable; confirm with
`lmflow kernels --json`.

```yaml
nodes:
  - name: acc
    kernel: FeedbackAddKernel
    input_ports: [in, out]
    output_ports: [out]
    back_edges: [out]
```

A feedback input is a capacity-1 latest-value register. It:

- Does not trigger node execution.
- Does not participate in timestamp alignment.
- Does not affect termination.
- Is empty on the first call unless a value was previously fed back.

The node still needs at least one forward input. A cycle without a marked
feedback edge is rejected.

## Validation checklist

Before running, ensure:

1. Every node has a unique name.
2. Every node has exactly one of `kernel` or `type`.
3. Every input edge has exactly one producer.
4. No undeclared executor is referenced.
5. Every non-source node has at least one forward input.
6. No unmarked cycle exists.
7. `max_in_flight` is compatible with the executor and kernel.
8. Queue capacities are compatible with the selected input policy.
9. CLI `run` graphs have no graph-level input/output ports.
10. `lmflow check-config graph.yaml --json` reports no errors.
