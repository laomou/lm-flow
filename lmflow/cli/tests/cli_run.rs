use std::fs;
use std::path::{Path, PathBuf};
use std::process::{Command, Output};
use std::sync::atomic::{AtomicUsize, Ordering};

static NEXT_TEMP_DIR: AtomicUsize = AtomicUsize::new(0);

struct TestDir(PathBuf);

impl TestDir {
    fn new() -> Self {
        let id = NEXT_TEMP_DIR.fetch_add(1, Ordering::Relaxed);
        let path = std::env::temp_dir().join(format!("lmflow-cli-run-{}-{id}", std::process::id()));
        let _ = fs::remove_dir_all(&path);
        fs::create_dir_all(&path).unwrap();
        Self(path)
    }

    fn path(&self) -> &Path {
        &self.0
    }

    fn write(&self, name: &str, contents: &str) -> PathBuf {
        let path = self.0.join(name);
        fs::write(&path, contents).unwrap();
        path
    }
}

impl Drop for TestDir {
    fn drop(&mut self) {
        let _ = fs::remove_dir_all(&self.0);
    }
}

fn lmflow() -> Command {
    Command::new(env!("CARGO_BIN_EXE_lmflow"))
}

fn json_stdout(output: &Output) -> serde_json::Value {
    serde_json::from_slice(&output.stdout)
        .unwrap_or_else(|error| panic!("invalid JSON stdout: {error}\n{output:?}"))
}

#[test]
fn help_and_version_are_available() {
    let help = lmflow().arg("--help").output().unwrap();
    assert!(help.status.success(), "{help:?}");
    let help = String::from_utf8(help.stdout).unwrap();
    assert!(help.contains("check-config"), "{help}");
    assert!(help.contains("run <graph.yaml>"), "{help}");
    assert!(help.contains("kernels [--json]"), "{help}");
    assert!(help.contains("-- <key=value>..."), "{help}");
    assert!(help.contains("${key}"), "{help}");

    let version = lmflow().arg("--version").output().unwrap();
    assert!(version.status.success(), "{version:?}");
    assert_eq!(
        String::from_utf8(version.stdout).unwrap().trim(),
        format!("lmflow {}", env!("CARGO_PKG_VERSION"))
    );
}

#[test]
fn kernels_json_is_sorted_and_lists_binary_file_kernels() {
    let output = lmflow().args(["kernels", "--json"]).output().unwrap();
    assert!(output.status.success(), "{output:?}");
    assert!(output.stderr.is_empty(), "{output:?}");
    let value = json_stdout(&output);
    assert_eq!(value["schema_version"], 1);
    let kernels = value["kernels"].as_array().unwrap();
    let names: Vec<_> = kernels
        .iter()
        .map(|kernel| kernel["name"].as_str().unwrap())
        .collect();
    let mut sorted = names.clone();
    sorted.sort_unstable();
    assert_eq!(names, sorted);
    assert!(
        names.iter().all(|name| !name.starts_with("__lmflow.")),
        "internal execution primitives must not be listed as user kernels: {names:?}"
    );
    for expected in ["FileSink", "FileSource"] {
        let kernel = kernels
            .iter()
            .find(|kernel| kernel["name"] == expected)
            .unwrap();
        assert_eq!(kernel["language"], "Rust");
    }
}

#[test]
fn run_executes_file_pipeline_with_paths_relative_to_task() {
    let dir = TestDir::new();
    dir.write("input.txt", "1\n\n2\n3\n");
    let task = dir.write(
        "task.yaml",
        r#"
nodes:
  - name: source
    kernel: FileSource
    output_ports: [out]
    options: { path: input.txt }
  - name: sink
    kernel: FileSink
    input_ports: [out]
    options: { path: output.txt }
"#,
    );

    let output = lmflow()
        .arg("run")
        .arg(&task)
        .arg("--json")
        .current_dir(env!("CARGO_MANIFEST_DIR"))
        .output()
        .unwrap();
    assert!(output.status.success(), "{output:?}");
    let value = json_stdout(&output);
    assert_eq!(value["ok"], true);
    assert_eq!(value["nodes"], 2);
    assert_eq!(value["counters"]["FileSource.records"], 3);
    assert_eq!(value["counters"]["FileSink.records"], 3);
    assert_eq!(
        fs::read_to_string(dir.path().join("output.txt")).unwrap(),
        "1\n2\n3\n"
    );
}

#[test]
fn run_substitutes_task_parameters_and_preserves_scalar_types() {
    let dir = TestDir::new();
    dir.write("input data.txt", "1\n2\n3\n");
    let task = dir.write(
        "task.yaml",
        r#"
max_queue_size: ${queue}
nodes:
  - name: source
    kernel: FileSource
    output_ports: [out]
    options: { path: "${input}" }
  - name: sink
    kernel: FileSink
    input_ports: [out]
    options: { path: "output-${name}.txt" }
"#,
    );

    let output = lmflow()
        .args(["run"])
        .arg(&task)
        .args([
            "--json",
            "--",
            "input=input data.txt",
            "queue=7",
            "name=result",
        ])
        .output()
        .unwrap();
    assert!(output.status.success(), "{output:?}");
    let value = json_stdout(&output);
    assert_eq!(value["ok"], true);
    assert_eq!(value["counters"]["FileSource.records"], 3);
    assert_eq!(value["counters"]["FileSink.records"], 3);
    assert_eq!(
        fs::read_to_string(dir.path().join("output-result.txt")).unwrap(),
        "1\n2\n3\n"
    );
}

#[test]
fn run_reports_missing_task_parameter() {
    let dir = TestDir::new();
    let task = dir.write(
        "task.yaml",
        r#"
nodes:
  - name: source
    kernel: FileSource
    output_ports: [out]
    options: { path: "${input}" }
"#,
    );
    let output = lmflow()
        .args(["run"])
        .arg(&task)
        .arg("--json")
        .output()
        .unwrap();
    assert_eq!(output.status.code(), Some(1), "{output:?}");
    let value = json_stdout(&output);
    assert_eq!(value["ok"], false);
    assert!(value["diagnostics"][0]["message"]
        .as_str()
        .unwrap()
        .contains("missing task parameter `input`"));
}

#[test]
fn run_reports_unused_task_parameter() {
    let dir = TestDir::new();
    let task = dir.write("task.yaml", "nodes: []\n");
    let output = lmflow()
        .args(["run"])
        .arg(&task)
        .args(["--json", "--", "unused=1"])
        .output()
        .unwrap();
    assert_eq!(output.status.code(), Some(1), "{output:?}");
    let value = json_stdout(&output);
    assert_eq!(value["ok"], false);
    assert!(value["diagnostics"][0]["message"]
        .as_str()
        .unwrap()
        .contains("unused task parameter(s): unused"));
}

#[test]
fn run_rejects_duplicate_task_parameters() {
    let dir = TestDir::new();
    let task = dir.write("task.yaml", "nodes: []\n");
    let output = lmflow()
        .args(["run"])
        .arg(&task)
        .args(["--", "input=a", "input=b"])
        .output()
        .unwrap();
    assert_eq!(output.status.code(), Some(2), "{output:?}");
    assert!(String::from_utf8(output.stderr)
        .unwrap()
        .contains("duplicate task parameter `input`"));
}

#[test]
fn run_rejects_invalid_task_parameter_keys() {
    let dir = TestDir::new();
    let task = dir.write("task.yaml", "nodes: []\n");
    let output = lmflow()
        .args(["run"])
        .arg(&task)
        .args(["--", "1bad=value"])
        .output()
        .unwrap();
    assert_eq!(output.status.code(), Some(2), "{output:?}");
    assert!(String::from_utf8(output.stderr)
        .unwrap()
        .contains("invalid task parameter key `1bad`"));
}

#[test]
fn run_substitutes_parameters_in_included_subgraphs() {
    let dir = TestDir::new();
    dir.write("input.txt", "4\n5\n");
    dir.write(
        "subgraphs.yaml",
        r#"
subgraphs:
  Read:
    input_ports: []
    output_ports: [out]
    nodes:
      - name: source
        kernel: FileSource
        output_ports: [out]
        options: { path: "${input}" }
"#,
    );
    let task = dir.write(
        "task.yaml",
        r#"
include: [subgraphs.yaml]
nodes:
  - name: read
    type: Read
    output_ports: [out]
  - name: sink
    kernel: FileSink
    input_ports: [out]
    options: { path: "${output}" }
"#,
    );

    let output = lmflow()
        .args(["run"])
        .arg(&task)
        .args(["--json", "--", "input=input.txt", "output=included.txt"])
        .output()
        .unwrap();
    assert!(output.status.success(), "{output:?}");
    let value = json_stdout(&output);
    assert_eq!(value["ok"], true);
    assert_eq!(value["counters"]["FileSource.records"], 2);
    assert_eq!(value["counters"]["FileSink.records"], 2);
    assert_eq!(
        fs::read_to_string(dir.path().join("included.txt")).unwrap(),
        "4\n5\n"
    );
}

#[test]
fn task_separator_keeps_help_flags_out_of_lmflow_options() {
    let dir = TestDir::new();
    let task = dir.write("task.yaml", "nodes: []\n");
    let output = lmflow()
        .args(["run"])
        .arg(&task)
        .args(["--", "--help"])
        .output()
        .unwrap();
    assert_eq!(output.status.code(), Some(2), "{output:?}");
    assert!(String::from_utf8(output.stderr)
        .unwrap()
        .contains("must use key=value"));
}

#[test]
fn run_reports_unknown_kernel_as_machine_readable_failure() {
    let dir = TestDir::new();
    let task = dir.write(
        "task.yaml",
        r#"
nodes:
  - { name: missing, kernel: DoesNotExist, output_ports: [out] }
"#,
    );
    let output = lmflow()
        .args(["run"])
        .arg(&task)
        .arg("--json")
        .output()
        .unwrap();
    assert_eq!(output.status.code(), Some(1), "{output:?}");
    let value = json_stdout(&output);
    assert_eq!(value["ok"], false);
    assert!(value["diagnostics"][0]["message"]
        .as_str()
        .unwrap()
        .contains("not registered"));
    assert!(String::from_utf8(output.stderr)
        .unwrap()
        .contains("not registered"));
}

#[test]
fn run_reports_bad_yaml_as_machine_readable_failure() {
    let dir = TestDir::new();
    let task = dir.write("task.yaml", "nodes: [\n");
    let output = lmflow()
        .args(["run"])
        .arg(&task)
        .arg("--json")
        .output()
        .unwrap();
    assert_eq!(output.status.code(), Some(1), "{output:?}");
    let value = json_stdout(&output);
    assert_eq!(value["ok"], false);
    assert!(!value["diagnostics"][0]["message"]
        .as_str()
        .unwrap()
        .is_empty());
}

#[test]
fn run_reports_runtime_failure_with_node_and_line_context() {
    let dir = TestDir::new();
    dir.write("input.txt", "1\nnot-an-i64\n");
    let task = dir.write(
        "task.yaml",
        r#"
nodes:
  - name: source
    kernel: FileSource
    output_ports: [out]
    options: { path: input.txt }
  - name: sink
    kernel: FileSink
    input_ports: [out]
    options: { path: output.txt }
"#,
    );
    let output = lmflow()
        .args(["run"])
        .arg(&task)
        .arg("--json")
        .output()
        .unwrap();
    assert_eq!(output.status.code(), Some(1), "{output:?}");
    let value = json_stdout(&output);
    assert_eq!(value["ok"], false);
    let message = value["diagnostics"][0]["message"].as_str().unwrap();
    assert!(message.contains("source"), "{message}");
    assert!(message.contains("line 2"), "{message}");
    assert!(message.contains("expected an i64"), "{message}");
    let stderr = String::from_utf8(output.stderr).unwrap();
    assert!(stderr.contains("source"), "{stderr}");
    assert!(stderr.contains("line 2"), "{stderr}");
}
