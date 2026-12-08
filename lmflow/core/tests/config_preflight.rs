mod common;

use lmflow::config::{GraphConfig, GraphPlan};

#[test]
fn preflight_does_not_require_kernel_registration() {
    let config = GraphConfig::preflight_from_yaml(
        r#"
nodes:
  - { name: pass, kernel: NotLinkedYet, output_ports: [out] }
output_ports: [out]
"#,
    )
    .unwrap();
    assert_eq!(config.nodes.len(), 1);
    assert_eq!(config.nodes[0].kernel, "NotLinkedYet");
}

#[test]
fn preflight_expands_subgraphs_and_clears_include() {
    let config = GraphConfig::preflight_from_yaml(
        r#"
nodes:
  - { name: stage, type: Tiny, input_ports: [in], output_ports: [out] }
input_ports: [in]
output_ports: [out]
subgraphs:
  Tiny:
    input_ports: [in]
    output_ports: [out]
    nodes:
      - { name: inner, kernel: NotLinkedYet, input_ports: [in], output_ports: [out] }
"#,
    )
    .unwrap();
    assert!(config.subgraphs.is_empty());
    assert_eq!(config.nodes[0].name, "stage/inner");
}

#[test]
fn preflight_rejects_invalid_topology_without_loading_kernels() {
    let error = GraphConfig::preflight_from_yaml(
        r#"
nodes:
  - { kernel: NotLinkedYet, input_ports: [missing] }
"#,
    )
    .unwrap_err();
    assert!(
        error.to_string().contains("nodes[0].input_ports[0]"),
        "{error}"
    );
}

#[test]
fn preflight_accepts_graph_input_as_graph_output() {
    GraphConfig::preflight_from_yaml(
        r#"
input_ports: [value]
output_ports: [value]
"#,
    )
    .unwrap();
}

#[test]
fn preflight_rejects_invalid_executor_and_sync_set() {
    let executor_error = GraphConfig::preflight_from_yaml(
        r#"
executors:
  - { name: host, type: DelegatingExecutor }
nodes:
  - { kernel: Source, executor: host, output_ports: [out] }
"#,
    )
    .unwrap_err();
    assert!(
        executor_error
            .to_string()
            .contains("source nodes cannot run"),
        "{executor_error}"
    );

    let policy_error = GraphConfig::preflight_from_yaml(
        r#"
nodes:
  - kernel: NotLinkedYet
    input_ports: [left, right]
    input_policy: { type: sync_set, sets: [[left]] }
input_ports: [left, right]
"#,
    )
    .unwrap_err();
    assert!(policy_error.to_string().contains("right"), "{policy_error}");
}

#[test]
fn graph_plan_matches_runtime_topology_shape() {
    let config = GraphConfig::from_yaml(
        r#"
nodes:
  - { name: first, kernel: NotLinkedYet, input_ports: [in], output_ports: [mid] }
  - { name: second, kernel: NotLinkedYet, input_ports: [mid], output_ports: [out] }
input_ports: [in]
output_ports: [out]
"#,
    )
    .unwrap();
    let plan = GraphPlan::build(config).unwrap();
    assert_eq!(plan.nodes.len(), 2);
    assert_eq!(plan.edges.len(), 3);
    let mid = plan.edges.iter().find(|edge| edge.name == "mid").unwrap();
    assert_eq!(mid.producer, Some(0));
    assert_eq!(mid.consumers, vec![1]);
    assert_eq!(plan.nodes[1].inputs, vec!["mid"]);
}

#[test]
fn graph_plan_accepts_consumer_declared_before_producer() {
    let config = GraphConfig::from_yaml(
        r#"
nodes:
  - { name: a, kernel: NotLinkedYet, input_ports: [in], output_ports: [mid] }
  - { name: c, kernel: NotLinkedYet, input_ports: [out_b], output_ports: [out] }
  - { name: b, kernel: NotLinkedYet, input_ports: [mid], output_ports: [out_b] }
input_ports: [in]
output_ports: [out]
"#,
    )
    .unwrap();
    let plan = GraphPlan::build(config).unwrap();
    let out_b = plan.edges.iter().find(|edge| edge.name == "out_b").unwrap();
    assert_eq!(out_b.producer, Some(2));
    assert_eq!(out_b.consumers, vec![1]);
}

#[test]
fn graph_plan_dot_uses_runtime_topology_theme() {
    let config = GraphConfig::from_yaml(
        r#"
nodes:
  - { name: pass, kernel: NotLinkedYet, input_ports: [in], output_ports: [out] }
input_ports: [in]
output_ports: [out]
"#,
    )
    .unwrap();
    let dot = GraphPlan::build(config).unwrap().to_dot();
    for expected in [
        "rankdir=LR",
        "newrank=true",
        "nodesep=0.35",
        "shape=box",
        "style=\"rounded,filled\"",
        "shape=cds",
        "fillcolor=\"#e8e8e8\"",
        "color=\"#777777\"",
    ] {
        assert!(dot.contains(expected), "missing `{expected}`:\n{dot}");
    }
}

#[test]
fn graph_plan_and_runtime_dot_share_topology_vocabulary() {
    common::register_test_kernels();
    let yaml = r#"
nodes:
  - { name: first, kernel: PassThrough, input_ports: [in], output_ports: [mid] }
  - { name: second, kernel: PassThrough, input_ports: [mid], output_ports: [out] }
input_ports: [in]
output_ports: [out]
"#;
    let plan_dot = GraphPlan::build(GraphConfig::from_yaml(yaml).unwrap())
        .unwrap()
        .to_dot();
    let runtime_dot = lmflow::Graph::from_yaml(yaml).unwrap().to_dot();
    for expected in ["first", "second", "PassThrough", "in", "mid", "out"] {
        assert!(
            plan_dot.contains(expected),
            "static DOT missing `{expected}`"
        );
        assert!(
            runtime_dot.contains(expected),
            "runtime DOT missing `{expected}`"
        );
    }
    for expected in [
        "rankdir=LR",
        "newrank=true",
        "shape=box",
        "style=\"rounded,filled\"",
        "shape=cds",
        "fillcolor=\"#e8e8e8\"",
    ] {
        assert!(
            plan_dot.contains(expected),
            "static DOT missing `{expected}`"
        );
        assert!(
            runtime_dot.contains(expected),
            "runtime DOT missing `{expected}`"
        );
    }
}

#[test]
fn graph_plan_diagnostics_match_runtime_warning_categories() {
    let plan = GraphPlan::build(
        GraphConfig::from_yaml(
            r#"
executors:
  - { name: idle, type: ThreadPoolExecutor, num_threads: 3 }
nodes:
  - { name: source, kernel: NotLinked, output_ports: [unused] }
input_ports: [orphan]
output_ports: []
"#,
        )
        .unwrap(),
    )
    .unwrap();
    let diagnostics = plan.diagnostics();
    let codes: Vec<_> = diagnostics
        .iter()
        .map(|diagnostic| diagnostic.code.as_str())
        .collect();
    assert!(codes.contains(&"unconsumed_graph_input"));
    assert!(codes.contains(&"unconsumed_node_output"));
    assert!(codes.contains(&"unused_executor"));
    let dot = plan.to_dot();
    for diagnostic in diagnostics {
        assert!(dot.contains(&diagnostic.code), "{dot}");
        assert!(dot.contains(&diagnostic.message), "{dot}");
    }
}

#[test]
fn preflight_rejects_single_forward_batch_capacity_below_batch_size() {
    let error = GraphConfig::preflight_from_yaml(
        r#"
nodes:
  - { name: source, kernel: NotLinkedYet, output_ports: [mid] }
  - name: batch
    kernel: NotLinkedYet
    input_ports: [mid]
    input_policy: { type: batch, capacity: 2 }
    input_queues: { packets: 1 }
"#,
    )
    .unwrap_err();
    let message = error.to_string();
    for needle in [
        "batch size 2",
        "capacity 1",
        "only forward input port `mid`",
        "can stall",
    ] {
        assert!(message.contains(needle), "{message}");
    }
}

#[test]
fn preflight_accepts_single_forward_batch_with_sufficient_or_unbounded_capacity() {
    for queues in [
        "",
        "    input_queues: { packets: 2 }\n",
        "    input_queues: { packets: 3 }\n",
        "    input_queues: { packets: 1, ports: { mid: { packets: 0 } } }\n",
        "    input_queues: { packets: 1, ports: { mid: { packets: 2 } } }\n",
    ] {
        let yaml = format!(
            r#"
nodes:
  - {{ name: source, kernel: NotLinkedYet, output_ports: [mid] }}
  - name: batch
    kernel: NotLinkedYet
    input_ports: [mid]
    input_policy: {{ type: batch, capacity: 2 }}
{queues}"#
        );
        GraphConfig::preflight_from_yaml(&yaml).unwrap_or_else(|error| panic!("{queues}: {error}"));
    }
}

#[test]
fn preflight_rejects_small_batch_queue_with_one_forward_port_and_back_edge() {
    let error = GraphConfig::preflight_from_yaml(
        r#"
nodes:
  - name: batch
    kernel: NotLinkedYet
    input_ports: [in, feedback]
    output_ports: [out]
    back_edges: [feedback]
    input_policy: { type: batch, capacity: 2 }
    input_queues: { packets: 1 }
input_ports: [in]
output_ports: [out]
"#,
    )
    .unwrap_err();
    assert!(
        error.to_string().contains("only forward input port `in`"),
        "{error}"
    );
}

#[test]
fn graph_plan_warns_for_multi_input_batch_capacity_below_batch_size() {
    let plan = GraphPlan::build(
        GraphConfig::from_yaml(
            r#"
nodes:
  - name: batch
    kernel: NotLinkedYet
    input_ports: [left, right]
    input_policy: { type: batch, capacity: 3 }
    input_queues:
      packets: 2
      ports:
        right: { packets: 4 }
input_ports: [left, right]
"#,
        )
        .unwrap(),
    )
    .unwrap();
    let warning = plan
        .diagnostics()
        .into_iter()
        .find(|diagnostic| diagnostic.code == "batch_queue_capacity_below_batch_size")
        .expect("multi-input batch capacity warning");
    assert!(warning.message.contains("`left`=2"), "{}", warning.message);
    assert!(
        !warning.message.contains("`right`=4"),
        "{}",
        warning.message
    );
    assert!(plan
        .to_dot()
        .contains("batch_queue_capacity_below_batch_size"));
}
