use std::collections::BTreeMap;
use std::env;
use std::ffi::CStr;
use std::fs::File;
use std::io::{self, BufRead, BufReader, BufWriter, Write};
use std::path::{Path, PathBuf};
use std::process::ExitCode;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Arc;
use std::time::{Duration, Instant};

use lmflow::config::StatsLevel;
use lmflow::config::{GraphConfig, GraphPlan};
use lmflow::kernel::{lookup, registered_names};
use lmflow::packet::type_id;
use lmflow::runtime::{set_log_callback, LOG_DEBUG, LOG_ERROR, LOG_INFO, LOG_WARN};
use lmflow::{
    register_kernel, Error, Graph, Kernel, KernelContract, KernelCtx, Packet, Result, State,
};
use serde_json::{json, Value};
use serde_yaml::Value as YamlValue;

const FILE_SOURCE: &str = "FileSource";
const FILE_SINK: &str = "FileSink";
const IM_READ: &str = "ImReadKernel";
const IM_WRITE: &str = "ImWriteKernel";

fn usage() -> &'static str {
    "usage: lmflow check-config <graph.yaml> [--json|--dot]\n       lmflow run <graph.yaml> [--json]\n       lmflow kernels [--json]\n       lmflow --help | --version"
}

fn help() -> &'static str {
    "lmflow - dataflow graph command-line interface\n\n\
     Commands:\n  \
       check-config <graph.yaml> [--json|--dot]\n      \
           Parse, expand, and validate a graph without loading kernels or starting threads.\n  \
       run <graph.yaml> [--json]\n      \
           Build and run a self-contained graph. FileSource/FileSink read and write I64 lines;\n      \
           OpenCV builds also provide ImReadKernel/ImWriteKernel and ImEncodeKernel/ImDecodeKernel.\n  \
       kernels [--json]\n      \
           List registered kernels and their implementation language.\n\n\
     Options:\n  \
       -h, --help       Show this help\n  \
       -V, --version    Show the version\n  \
       --json           Emit machine-readable JSON on stdout\n  \
       --dot            Emit Graphviz DOT (check-config only)\n\n\
     Exit codes: 0 success, 1 configuration/runtime failure, 2 usage error, 130 interrupted."
}

fn main() -> ExitCode {
    let args: Vec<String> = env::args().skip(1).collect();
    if args.is_empty() {
        eprintln!("{}", usage());
        return ExitCode::from(2);
    }
    if args.len() == 1 && matches!(args[0].as_str(), "--version" | "-V") {
        println!("lmflow {}", env!("CARGO_PKG_VERSION"));
        return ExitCode::SUCCESS;
    }
    if args.iter().any(|arg| arg == "--help" || arg == "-h") {
        print!("{}", help());
        return ExitCode::SUCCESS;
    }

    match args[0].as_str() {
        "check-config" => check_config(&args[1..]),
        "run" => run_graph_command(&args[1..]),
        "kernels" => list_kernels(&args[1..]),
        _ => {
            eprintln!("{}", usage());
            ExitCode::from(2)
        }
    }
}

#[derive(Debug)]
struct UsageError;

fn parse_graph_args(
    args: &[String],
    allow_dot: bool,
) -> std::result::Result<(String, bool, bool), UsageError> {
    let mut path = None;
    let mut json_output = false;
    let mut dot_output = false;
    for arg in args {
        match arg.as_str() {
            "--json" => json_output = true,
            "--dot" if allow_dot => dot_output = true,
            _ if arg.starts_with('-') => return Err(UsageError),
            _ if path.is_none() => path = Some(arg.clone()),
            _ => return Err(UsageError),
        }
    }
    let path = path.ok_or(UsageError)?;
    if json_output && dot_output {
        return Err(UsageError);
    }
    Ok((path, json_output, dot_output))
}

fn error_json(path: Option<&str>, error: &Error) -> Value {
    json!({
        "ok": false,
        "path": path,
        "diagnostics": [{
            "message": error.to_string(),
            "code": error.code(),
        }],
    })
}

fn report_error(
    command: &str,
    path: Option<&str>,
    json_output: bool,
    error: &Error,
    exit_code: u8,
) -> ExitCode {
    match path {
        Some(path) => eprintln!("{command} {path}: [code {}] {error}", error.code()),
        None => eprintln!("{command}: [code {}] {error}", error.code()),
    }
    if json_output {
        println!("{}", error_json(path, error));
    }
    ExitCode::from(exit_code)
}

fn check_config(args: &[String]) -> ExitCode {
    let (path, json_output, dot_output) = match parse_graph_args(args, true) {
        Ok(parsed) => parsed,
        Err(UsageError) => {
            eprintln!("{}", usage());
            return ExitCode::from(2);
        }
    };

    let plan = match GraphConfig::from_yaml_file(&path).and_then(GraphPlan::build) {
        Ok(plan) => plan,
        Err(error) => {
            return report_error("check-config", Some(&path), json_output, &error, 1);
        }
    };

    if dot_output {
        print!("{}", plan.to_dot());
    } else if json_output {
        println!("{}", summary_json(&path, &plan));
    } else {
        print_summary(&path, &plan);
    }
    ExitCode::SUCCESS
}

fn list_kernels(args: &[String]) -> ExitCode {
    if args.len() > 1 || (args.len() == 1 && args[0] != "--json") {
        eprintln!("{}", usage());
        return ExitCode::from(2);
    }
    if let Err(error) = register_file_kernels() {
        return report_error(
            "kernels",
            None,
            args.first().is_some_and(|arg| arg == "--json"),
            &error,
            1,
        );
    }

    let kernels: Vec<Value> = registered_names()
        .into_iter()
        .map(|name| {
            let language = lookup(&name)
                .map(|registration| registration.language.label().to_string())
                .unwrap_or_else(|| "unknown".to_string());
            json!({ "name": name, "language": language })
        })
        .collect();
    if args.first().map(String::as_str) == Some("--json") {
        println!(
            "{}",
            json!({
                "schema_version": 1,
                "kernels": kernels,
            })
        );
    } else {
        for kernel in kernels {
            println!(
                "{:<24} {}",
                kernel["name"].as_str().unwrap_or_default(),
                kernel["language"].as_str().unwrap_or_default()
            );
        }
    }
    ExitCode::SUCCESS
}

fn run_graph_command(args: &[String]) -> ExitCode {
    let (path, json_output, _) = match parse_graph_args(args, false) {
        Ok(parsed) => parsed,
        Err(UsageError) => {
            eprintln!("{}", usage());
            return ExitCode::from(2);
        }
    };
    run_graph(&path, json_output)
}

fn run_graph(path: &str, json_output: bool) -> ExitCode {
    install_log_sink();
    if let Err(error) = register_file_kernels() {
        return report_error("run", Some(path), json_output, &error, 1);
    }

    let interrupted = Arc::new(AtomicBool::new(false));
    let handler_flag = Arc::clone(&interrupted);
    if let Err(error) = ctrlc::set_handler(move || {
        handler_flag.store(true, Ordering::SeqCst);
    }) {
        eprintln!("run: warning: could not install Ctrl-C handler: {error}");
    }

    let started = Instant::now();
    let mut config = match GraphConfig::from_yaml_file(path) {
        Ok(config) => config,
        Err(error) => return report_error("run", Some(path), json_output, &error, 1),
    };
    if let Err(error) = prepare_run_config(&mut config, Path::new(path)) {
        return report_error("run", Some(path), json_output, &error, 1);
    }
    let graph = match Graph::from_config(config) {
        Ok(graph) => graph,
        Err(error) => return report_error("run", Some(path), json_output, &error, 1),
    };
    if let Err(error) = graph.start() {
        return report_error("run", Some(path), json_output, &error, 1);
    }

    let result = wait_for_graph(&graph, &interrupted);
    match result {
        Ok(()) => {
            let elapsed_ms = started.elapsed().as_millis();
            let counters: BTreeMap<String, i64> = graph
                .counter_names()
                .into_iter()
                .map(|name| {
                    let value = graph.counter_value(&name);
                    (name, value)
                })
                .collect();
            if json_output {
                println!(
                    "{}",
                    json!({
                        "ok": true,
                        "path": path,
                        "nodes": graph.node_count(),
                        "elapsed_ms": elapsed_ms,
                        "counters": counters,
                    })
                );
            } else {
                println!("ok: {path}");
                println!("completed: {} nodes in {elapsed_ms} ms", graph.node_count());
                for (name, value) in counters {
                    println!("  {name}: {value}");
                }
            }
            ExitCode::SUCCESS
        }
        Err(error) => {
            let exit_code = if error == Error::Cancelled { 130 } else { 1 };
            report_error("run", Some(path), json_output, &error, exit_code)
        }
    }
}

fn wait_for_graph(graph: &Graph, interrupted: &AtomicBool) -> Result<()> {
    loop {
        if interrupted.load(Ordering::SeqCst) {
            graph.cancel();
            return graph.wait_done();
        }
        match graph.wait_done_timeout(Duration::from_millis(50)) {
            // A terminated graph may be returning a kernel-originated timeout error;
            // do not confuse it with this polling timeout and wait forever.
            Err(Error::Timeout) if graph.state() != State::Terminated => {}
            result => return result,
        }
    }
}

fn prepare_run_config(config: &mut GraphConfig, config_path: &Path) -> Result<()> {
    if config.nodes.is_empty() {
        return Err(Error::InvalidArg(
            "run requires a graph with at least one node".into(),
        ));
    }
    if !config.input_ports.is_empty() || !config.output_ports.is_empty() {
        return Err(Error::InvalidArg(
            "run requires a self-contained graph without graph input_ports or output_ports; use check-config to validate host-driven graphs".into(),
        ));
    }
    let base = config_path
        .parent()
        .filter(|parent| !parent.as_os_str().is_empty())
        .unwrap_or_else(|| Path::new("."));
    for (index, node) in config.nodes.iter_mut().enumerate() {
        resolve_node_paths(node, base, &format!("nodes[{index}]"))?;
    }
    Ok(())
}

fn resolve_node_paths(
    node: &mut lmflow::config::NodeConfig,
    base: &Path,
    context: &str,
) -> Result<()> {
    if let Some(block) = node.block.as_mut() {
        for (index, child) in block.iter_mut().enumerate() {
            resolve_node_paths(child, base, &format!("{context}.block[{index}]"))?;
        }
    }
    if !matches!(
        node.kernel.as_str(),
        FILE_SOURCE | FILE_SINK | IM_READ | IM_WRITE
    ) {
        return Ok(());
    }
    let raw_path = node
        .options
        .get("path")
        .and_then(YamlValue::as_str)
        .ok_or_else(|| {
            Error::InvalidArg(format!(
                "{context}.options.path must be a string for kernel {}",
                node.kernel
            ))
        })?;
    if raw_path.trim().is_empty() {
        return Err(Error::InvalidArg(format!(
            "{context}.options.path must not be empty for kernel {}",
            node.kernel
        )));
    }
    let path = PathBuf::from(raw_path);
    let resolved = if path.is_absolute() {
        path
    } else {
        base.join(path)
    };
    let mut options = match std::mem::replace(&mut node.options, YamlValue::Null) {
        YamlValue::Mapping(options) => options,
        _ => {
            return Err(Error::InvalidArg(format!(
                "{context}.options must be a mapping for kernel {}",
                node.kernel
            )));
        }
    };
    options.insert(
        YamlValue::String("path".into()),
        YamlValue::String(resolved.to_string_lossy().into_owned()),
    );
    node.options = YamlValue::Mapping(options);
    Ok(())
}

unsafe extern "C" fn log_to_stderr(
    _user: *mut std::ffi::c_void,
    level: i32,
    message: *const std::ffi::c_char,
) {
    if message.is_null() {
        return;
    }
    let message = CStr::from_ptr(message).to_string_lossy();
    let prefix = match level {
        LOG_ERROR => "error",
        LOG_WARN => "warn",
        LOG_INFO => "info",
        LOG_DEBUG => "debug",
        _ => "log",
    };
    let _ = writeln!(io::stderr().lock(), "[{prefix}] {message}");
}

fn install_log_sink() {
    set_log_callback(Some(log_to_stderr), std::ptr::null_mut());
}

#[derive(Default)]
struct FileSourceKernel {
    path: PathBuf,
    reader: Option<BufReader<File>>,
    line: String,
    line_number: u64,
    records: i64,
}

impl Kernel for FileSourceKernel {
    fn get_contract(contract: &mut KernelContract) {
        contract.output_type(0, type_id::I64);
    }

    fn open(&mut self, cc: &mut KernelCtx) -> Result<()> {
        let path = cc.option_str("path", "");
        if path.is_empty() {
            return Err(cc.fail("FileSource requires a non-empty path option"));
        }
        self.path = PathBuf::from(path);
        let file = File::open(&self.path)
            .map_err(|error| cc.fail(&format!("cannot open {}: {error}", self.path.display())))?;
        self.reader = Some(BufReader::new(file));
        self.line.clear();
        self.line_number = 0;
        self.records = 0;
        Ok(())
    }

    fn process(&mut self, cc: &mut KernelCtx) -> Result<()> {
        let reader = self
            .reader
            .as_mut()
            .ok_or_else(|| cc.fail("FileSource is not open"))?;
        loop {
            self.line.clear();
            let read = reader.read_line(&mut self.line).map_err(|error| {
                cc.fail(&format!(
                    "cannot read {} near line {}: {error}",
                    self.path.display(),
                    self.line_number + 1
                ))
            })?;
            if read == 0 {
                cc.source_done();
                return Ok(());
            }
            self.line_number += 1;
            let line = self.line.trim();
            if line.is_empty() {
                continue;
            }
            let value = line.parse::<i64>().map_err(|error| {
                cc.fail(&format!(
                    "{} line {}: expected an i64, got {:?}: {error}",
                    self.path.display(),
                    self.line_number,
                    line
                ))
            })?;
            cc.emit(0, Packet::from_i64(value))?;
            self.records += 1;
            cc.counter_add("FileSource.records", 1);
            return Ok(());
        }
    }
}

#[derive(Default)]
struct FileSinkKernel {
    path: PathBuf,
    writer: Option<BufWriter<File>>,
    records: i64,
}

impl Kernel for FileSinkKernel {
    fn get_contract(contract: &mut KernelContract) {
        contract.input_type(0, type_id::I64);
    }

    fn open(&mut self, cc: &mut KernelCtx) -> Result<()> {
        let path = cc.option_str("path", "");
        if path.is_empty() {
            return Err(cc.fail("FileSink requires a non-empty path option"));
        }
        self.path = PathBuf::from(path);
        let file = File::create(&self.path)
            .map_err(|error| cc.fail(&format!("cannot create {}: {error}", self.path.display())))?;
        self.writer = Some(BufWriter::new(file));
        self.records = 0;
        Ok(())
    }

    fn process(&mut self, cc: &mut KernelCtx) -> Result<()> {
        let value = cc
            .input(0)
            .and_then(Packet::as_i64)
            .ok_or_else(|| cc.fail("FileSink expected one I64 packet on input port 0"))?;
        let writer = self
            .writer
            .as_mut()
            .ok_or_else(|| cc.fail("FileSink is not open"))?;
        writeln!(writer, "{value}")
            .map_err(|error| cc.fail(&format!("cannot write {}: {error}", self.path.display())))?;
        self.records += 1;
        cc.counter_add("FileSink.records", 1);
        Ok(())
    }

    fn close(&mut self, cc: &mut KernelCtx) -> Result<()> {
        if let Some(mut writer) = self.writer.take() {
            writer.flush().map_err(|error| {
                cc.fail(&format!("cannot flush {}: {error}", self.path.display()))
            })?;
        }
        if cc.log_enabled() {
            cc.log(
                LOG_INFO,
                &format!(
                    "FileSink wrote {} record(s) to {}",
                    self.records,
                    self.path.display()
                ),
            );
        }
        Ok(())
    }
}

fn register_file_kernels() -> Result<()> {
    register_kernel::<FileSourceKernel>(FILE_SOURCE)?;
    register_kernel::<FileSinkKernel>(FILE_SINK)?;
    Ok(())
}

fn summary_json(path: &str, plan: &GraphPlan) -> serde_json::Value {
    let config = &plan.config;
    json!({
        "ok": true,
        "path": path,
        "nodes": config.nodes.iter().map(|node| json!({
            "name": node.name,
            "kernel": if node.r#type == "route" { "__lmflow.route" } else { &node.kernel },
            "type": node.r#type,
            "route": node.route.as_ref().map(|route| json!({
                "mode": format!("{:?}", route.mode).to_lowercase(),
                "unmatched": route.unmatched,
                "rules": route.routes.iter().map(|rule| json!({
                    "to": rule.to,
                    "default": rule.default,
                    "when": rule.when.as_ref().map(|predicate| predicate.summary()),
                })).collect::<Vec<_>>(),
            })),
            "executor": if node.executor.is_empty() { "default" } else { &node.executor },
            "inputs": node.input_ports,
            "outputs": node.output_ports,
            "input_policy": node.input_policy.r#type,
            "max_in_flight": node.max_in_flight,
            "rate_hz": node.rate,
            "input_queue_packets": node.input_queues.packets,
        })).collect::<Vec<_>>(),
        "diagnostics": plan.diagnostics().iter().map(|diagnostic| json!({
            "code": diagnostic.code,
            "message": diagnostic.message,
        })).collect::<Vec<_>>(),
        "executors": config.executors.iter().map(|executor| json!({
            "name": executor.name,
            "type": if executor.r#type.is_empty() {
                "ThreadPoolExecutor"
            } else {
                &executor.r#type
            },
            "threads": executor.num_threads,
            "affinity": executor.affinity,
            "priority": executor.priority,
        })).collect::<Vec<_>>(),
        "graph_inputs": config.input_ports,
        "graph_outputs": config.output_ports,
        "edges": plan.edges.iter().map(|edge| json!({
            "name": edge.name,
            "producer": edge.producer.map(|index| format!("nodes[{index}]")).unwrap_or_else(|| "graph".into()),
            "consumers": edge.consumers.iter().map(|index| format!("nodes[{index}]")).collect::<Vec<_>>(),
        })).collect::<Vec<_>>(),
        "subgraphs_expanded": config.subgraphs.is_empty(),
        "stats": stats_name(config.effective_stats_level()),
    })
}

fn print_summary(path: &str, plan: &GraphPlan) {
    let config = &plan.config;
    println!("ok: {path}");
    println!(
        "nodes: {} | executors: {} | graph inputs: {} | graph outputs: {}",
        config.nodes.len(),
        config.executors.len(),
        config.input_ports.len(),
        config.output_ports.len()
    );
    for edge in &plan.edges {
        println!(
            "  edge {}: producer={} consumers={}",
            edge.name,
            edge.producer
                .map(|index| format!("nodes[{index}]"))
                .unwrap_or_else(|| "graph".into()),
            edge.consumers.len()
        );
    }
    for (index, node) in config.nodes.iter().enumerate() {
        let name = if node.name.is_empty() {
            "<unnamed>"
        } else {
            &node.name
        };
        let executor = if node.executor.is_empty() {
            "default"
        } else {
            &node.executor
        };
        println!(
            "  node[{index}] {name}: kernel={} executor={} inputs={} outputs={}",
            node.kernel,
            executor,
            node.input_ports.len(),
            node.output_ports.len()
        );
    }
    println!("configuration-only preflight: no executors or kernel instances created");
}

fn stats_name(level: StatsLevel) -> &'static str {
    match level {
        StatsLevel::Off => "off",
        StatsLevel::Basic => "basic",
        StatsLevel::Full => "full",
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn node(kernel: &str, path: &str) -> lmflow::config::NodeConfig {
        serde_yaml::from_str(&format!("kernel: {kernel}\noptions:\n  path: '{path}'\n")).unwrap()
    }

    #[test]
    fn image_paths_resolve_relative_to_task_file() {
        let base = Path::new("examples/image_io");
        for kernel in ["ImReadKernel", "ImWriteKernel"] {
            let mut node = node(kernel, "frame.png");
            resolve_node_paths(&mut node, base, "nodes[0]").unwrap();
            assert_eq!(
                node.options["path"].as_str(),
                Some("examples/image_io/frame.png")
            );
        }
    }

    #[test]
    fn absolute_image_paths_are_preserved() {
        let absolute = std::env::current_dir()
            .unwrap()
            .join("images")
            .join("frame.png")
            .display()
            .to_string();
        let mut node = node("ImReadKernel", &absolute);
        resolve_node_paths(&mut node, Path::new("elsewhere"), "nodes[0]").unwrap();
        assert_eq!(node.options["path"].as_str(), Some(absolute.as_str()));
    }
}
