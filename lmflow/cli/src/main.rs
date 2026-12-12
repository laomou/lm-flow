use std::collections::{BTreeMap, BTreeSet};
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
const INTERNAL_KERNEL_PREFIX: &str = "__lmflow.";

mod plugin;

fn is_user_visible_kernel(name: &str) -> bool {
    // Core execution primitives such as __lmflow.route and __lmflow.block use
    // this reserved namespace; they are not user-facing registered kernels.
    !name.starts_with(INTERNAL_KERNEL_PREFIX)
}

fn usage() -> &'static str {
    "usage: lmflow check-config <graph.yaml> [--json|--dot] [-- <key=value>...]\n       lmflow run <graph.yaml> [--json] [-- <key=value>...]\n       lmflow kernels [--json]\n       lmflow --help | --version"
}

fn help() -> &'static str {
    "lmflow - dataflow graph command-line interface\n\n\
     Commands:\n  \
       check-config <graph.yaml> [--json|--dot] [-- <key=value>...]\n      \
           Parse, expand, and validate a graph without instantiating kernels or starting threads.\n  \
       run <graph.yaml> [--json] [-- <key=value>...]\n      \
           Build and run a self-contained graph. FileSource/FileSink read and write I64 lines.\n  \
       kernels [--json]\n      \
           List registered kernels and their implementation language.\n      \
            Loads plugins from kernels/ next to the executable and LMFLOW_KERNEL_PATH.\n\n\
     Options:\n  \
       -h, --help       Show this help\n  \
       -V, --version    Show the version\n  \
       --json           Emit machine-readable JSON on stdout\n  \
       --dot            Emit Graphviz DOT (check-config only)
\n  \
       --               Separate LMFlow options from task key=value parameters
\n  \
      Task parameters:\n  \
        YAML scalars may reference ${key}. A whole-value placeholder preserves the\n  \
        YAML scalar type of the parameter value; embedded placeholders insert raw text.\n  \
        Missing placeholders, duplicate keys, and unused parameters are errors.\n\n\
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
    let option_args = &args[..args
        .iter()
        .position(|arg| arg == "--")
        .unwrap_or(args.len())];
    if option_args.iter().any(|arg| arg == "--help" || arg == "-h") {
        print!("{}", help());
        return ExitCode::SUCCESS;
    }

    if !matches!(args[0].as_str(), "check-config" | "run" | "kernels") {
        eprintln!("{}", usage());
        return ExitCode::from(2);
    }
    let _plugins = match plugin::load_kernel_plugins() {
        Ok(plugins) => plugins,
        Err(error) => {
            eprintln!("lmflow: {error}");
            return ExitCode::from(1);
        }
    };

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
struct GraphArgs {
    path: String,
    json_output: bool,
    dot_output: bool,
    params: BTreeMap<String, String>,
}

#[derive(Debug)]
struct UsageError(String);

impl std::fmt::Display for UsageError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.write_str(&self.0)
    }
}

fn is_valid_parameter_key(key: &str) -> bool {
    let mut chars = key.chars();
    matches!(chars.next(), Some(ch) if ch.is_ascii_alphabetic() || ch == '_')
        && chars.all(|ch| ch.is_ascii_alphanumeric() || ch == '_')
}

fn parse_graph_args(
    args: &[String],
    allow_dot: bool,
) -> std::result::Result<GraphArgs, UsageError> {
    let separator = args.iter().position(|arg| arg == "--");
    let (options, task_args) = match separator {
        Some(index) => (&args[..index], &args[index + 1..]),
        None => (args, &[][..]),
    };
    let mut path = None;
    let mut json_output = false;
    let mut dot_output = false;
    for arg in options {
        match arg.as_str() {
            "--json" => json_output = true,
            "--dot" if allow_dot => dot_output = true,
            _ if arg.starts_with('-') => {
                return Err(UsageError(format!("unexpected option `{arg}`")));
            }
            _ if path.is_none() => path = Some(arg.clone()),
            _ => return Err(UsageError(format!("unexpected argument `{arg}`"))),
        }
    }
    let path = path.ok_or_else(|| UsageError("missing <graph.yaml>".into()))?;
    if json_output && dot_output {
        return Err(UsageError("--json and --dot are mutually exclusive".into()));
    }

    let mut params = BTreeMap::new();
    for arg in task_args {
        let (key, value) = arg
            .split_once('=')
            .ok_or_else(|| UsageError(format!("task parameter `{arg}` must use key=value")))?;
        if !is_valid_parameter_key(key) {
            return Err(UsageError(format!("invalid task parameter key `{key}`")));
        }
        if params.insert(key.to_string(), value.to_string()).is_some() {
            return Err(UsageError(format!("duplicate task parameter `{key}`")));
        }
    }
    Ok(GraphArgs {
        path,
        json_output,
        dot_output,
        params,
    })
}

struct ParameterSubstituter<'a> {
    params: &'a BTreeMap<String, String>,
    used: BTreeSet<String>,
}

impl<'a> ParameterSubstituter<'a> {
    fn new(params: &'a BTreeMap<String, String>) -> Self {
        Self {
            params,
            used: BTreeSet::new(),
        }
    }

    fn substitute_document(&mut self, text: &str) -> Result<String> {
        // Mask placeholders before parsing so forms such as [${port}] remain valid
        // YAML. Parameter values are inserted only after parsing, never interpolated into source.
        let (masked, prefix, keys) = mask_placeholders(text)?;
        let mut document: YamlValue = serde_yaml::from_str(&masked)
            .map_err(|error| Error::InvalidArg(format!("YAML parse failed: {error}")))?;
        self.substitute_value(&mut document, &prefix, &keys)?;
        serde_yaml::to_string(&document).map_err(|error| {
            Error::InvalidArg(format!("failed to serialize substituted YAML: {error}"))
        })
    }

    fn substitute_value(
        &mut self,
        value: &mut YamlValue,
        prefix: &str,
        keys: &[String],
    ) -> Result<()> {
        match value {
            YamlValue::String(text) => {
                if let Some(index) = whole_placeholder_index(text, prefix, keys) {
                    let raw = self.parameter(&keys[index])?;
                    *value = parse_parameter_value(raw);
                } else {
                    *text = self.substitute_string(text, prefix, keys)?;
                }
            }
            YamlValue::Sequence(items) => {
                for item in items {
                    self.substitute_value(item, prefix, keys)?;
                }
            }
            YamlValue::Mapping(map) => {
                for (key, item) in map {
                    if matches!(key, YamlValue::String(text) if text.contains(prefix)) {
                        return Err(Error::InvalidArg(
                            "task parameter placeholders are only supported in scalar values, not mapping keys".into(),
                        ));
                    }
                    self.substitute_value(item, prefix, keys)?;
                }
            }
            _ => {}
        }
        Ok(())
    }

    fn parameter(&mut self, key: &str) -> Result<&'a str> {
        let value = self
            .params
            .get(key)
            .ok_or_else(|| Error::InvalidArg(format!("missing task parameter `{key}`")))?;
        self.used.insert(key.to_string());
        Ok(value)
    }

    fn substitute_string(&mut self, text: &str, prefix: &str, keys: &[String]) -> Result<String> {
        let mut output = String::with_capacity(text.len());
        let mut rest = text;
        while let Some(start) = rest.find(prefix) {
            output.push_str(&rest[..start]);
            let after = &rest[start..];
            let end = prefix.len()
                + after[prefix.len()..].find("__").ok_or_else(|| {
                    Error::InvalidArg("internal task parameter placeholder is malformed".into())
                })?;
            let index = parse_placeholder_index(&after[prefix.len()..end], keys.len())?;
            output.push_str(self.parameter(&keys[index])?);
            rest = &after[end + 2..];
        }
        output.push_str(rest);
        Ok(output)
    }

    fn ensure_all_used(&self) -> Result<()> {
        let unused: Vec<_> = self
            .params
            .keys()
            .filter(|key| !self.used.contains(*key))
            .cloned()
            .collect();
        if unused.is_empty() {
            Ok(())
        } else {
            Err(Error::InvalidArg(format!(
                "unused task parameter(s): {}",
                unused.join(", ")
            )))
        }
    }
}

fn mask_placeholders(text: &str) -> Result<(String, String, Vec<String>)> {
    let mut prefix = "__LMFLOW_TASK_PARAM_".to_string();
    while text.contains(&prefix) {
        prefix.push('_');
    }
    let mut masked = String::with_capacity(text.len());
    let mut keys = Vec::new();
    let mut quote = None;
    let mut block_indent = None;
    let mut flow_depth = 0usize;

    // YAML comments are not scalar values. Scan the source instead of searching
    // raw text so placeholder-like comments are ignored, while unquoted forms
    // such as [${port}] can still be masked before parsing.
    for line in text.split_inclusive('\n') {
        let indent = line.bytes().take_while(|byte| *byte == b' ').count();
        let content = line.trim_start_matches([' ', '\r', '\n']);
        if let Some(parent_indent) = block_indent {
            if content.trim().is_empty() || indent > parent_indent {
                mask_placeholder_text(line, &prefix, &mut masked, &mut keys)?;
                continue;
            }
            block_indent = None;
        }

        let bytes = line.as_bytes();
        let mut index = 0;
        let mut plain = false;
        let mut block_allowed = true;
        while index < bytes.len() {
            if let Some(delimiter) = quote {
                // A quote carried over from the previous line continues at its
                // first character; it is not a new opening delimiter.
                let start = index;
                let end = quoted_scalar_end(line, start, delimiter);
                index = end.unwrap_or(bytes.len());
                mask_placeholder_text(&line[start..index], &prefix, &mut masked, &mut keys)?;
                if end.is_none() {
                    break;
                }
                quote = None;
                plain = true;
                continue;
            }

            let byte = bytes[index];
            if byte == b'#' && (index == 0 || bytes[index - 1].is_ascii_whitespace()) {
                masked.push_str(&line[index..]);
                break;
            }
            if byte == b'$' && bytes.get(index + 1) == Some(&b'{') {
                let end = line[index + 2..]
                    .find('}')
                    .ok_or_else(|| Error::InvalidArg("unterminated `${...}` placeholder".into()))?;
                let end = index + 2 + end + 1;
                mask_placeholder_text(&line[index..end], &prefix, &mut masked, &mut keys)?;
                index = end;
                plain = true;
                block_allowed = false;
                continue;
            }
            if matches!(byte, b'\'' | b'"') && !plain {
                masked.push(byte as char);
                let start = index + 1;
                let end = quoted_scalar_end(line, start, byte);
                index = end.unwrap_or(bytes.len());
                mask_placeholder_text(&line[start..index], &prefix, &mut masked, &mut keys)?;
                if end.is_none() {
                    quote = Some(byte);
                } else {
                    plain = true;
                }
                continue;
            }
            if block_allowed && matches!(byte, b'&' | b'!') {
                let end = line[index..]
                    .find(|ch: char| ch.is_ascii_whitespace())
                    .map_or(line.len(), |offset| index + offset);
                masked.push_str(&line[index..end]);
                index = end;
                continue;
            }
            if matches!(byte, b'|' | b'>') && block_allowed {
                if let Some(header_end) = block_scalar_header_end(line, index) {
                    masked.push_str(&line[index..header_end]);
                    block_indent = Some(indent);
                    index = header_end;
                    continue;
                }
            }
            let ch = line[index..].chars().next().unwrap();
            masked.push(ch);
            if ch.is_ascii_whitespace() {
                index += ch.len_utf8();
                continue;
            }
            let next = bytes.get(index + ch.len_utf8()).copied();
            let separator = matches!(byte, b'[' | b'{' | b',')
                || (matches!(byte, b':' | b'-' | b'?')
                    && (flow_depth > 0 || next.is_none_or(|next| next.is_ascii_whitespace())));
            if matches!(byte, b'[' | b'{') && !plain {
                flow_depth += 1;
            } else if matches!(byte, b']' | b'}') && flow_depth > 0 {
                flow_depth -= 1;
            }
            plain = !separator;
            block_allowed = separator;
            index += ch.len_utf8();
        }
    }
    Ok((masked, prefix, keys))
}

fn mask_placeholder_text(
    text: &str,
    prefix: &str,
    masked: &mut String,
    keys: &mut Vec<String>,
) -> Result<()> {
    let mut rest = text;
    while let Some(start) = rest.find("${") {
        masked.push_str(&rest[..start]);
        let after = &rest[start + 2..];
        let end = after
            .find('}')
            .ok_or_else(|| Error::InvalidArg("unterminated `${...}` placeholder".into()))?;
        let key = &after[..end];
        if !is_valid_parameter_key(key) {
            return Err(Error::InvalidArg(format!(
                "invalid task parameter placeholder `${{{key}}}`"
            )));
        }
        masked.push_str(&format!("{prefix}{}__", keys.len()));
        keys.push(key.to_string());
        rest = &after[end + 1..];
    }
    masked.push_str(rest);
    Ok(())
}

fn quoted_scalar_end(text: &str, start: usize, quote: u8) -> Option<usize> {
    let bytes = text.as_bytes();
    let mut index = start;
    while index < bytes.len() {
        match bytes[index] {
            b'\\' if quote == b'"' => index += 2,
            byte if byte == quote => {
                if quote == b'\'' && bytes.get(index + 1) == Some(&quote) {
                    index += 2;
                } else {
                    return Some(index + 1);
                }
            }
            _ => index += 1,
        }
    }
    None
}

fn block_scalar_header_end(text: &str, start: usize) -> Option<usize> {
    let bytes = text.as_bytes();
    let mut index = start + 1;
    let mut saw_chomp = false;
    let mut saw_indent = false;
    while let Some(byte) = bytes.get(index).copied() {
        if matches!(byte, b'+' | b'-') && !saw_chomp {
            saw_chomp = true;
            index += 1;
        } else if matches!(byte, b'1'..=b'9') && !saw_indent {
            saw_indent = true;
            index += 1;
        } else {
            break;
        }
    }
    if index < bytes.len() && !bytes[index].is_ascii_whitespace() && bytes[index] != b'#' {
        return None;
    }
    Some(index)
}

fn whole_placeholder_index(text: &str, prefix: &str, keys: &[String]) -> Option<usize> {
    let inner = text.strip_prefix(prefix)?.strip_suffix("__")?;
    parse_placeholder_index(inner, keys.len()).ok()
}

fn parse_placeholder_index(text: &str, key_count: usize) -> Result<usize> {
    if text.is_empty() || !text.bytes().all(|byte| byte.is_ascii_digit()) {
        return Err(Error::InvalidArg(
            "internal task parameter placeholder is malformed".into(),
        ));
    }
    let index = text.parse::<usize>().map_err(|_| {
        Error::InvalidArg("internal task parameter placeholder is malformed".into())
    })?;
    if index >= key_count {
        return Err(Error::InvalidArg(
            "internal task parameter placeholder is malformed".into(),
        ));
    }
    Ok(index)
}

fn parse_parameter_value(raw: &str) -> YamlValue {
    if raw.is_empty() {
        return YamlValue::String(String::new());
    }
    if let Ok(value) = serde_yaml::from_str::<YamlValue>(raw) {
        if !matches!(&value, YamlValue::Sequence(_) | YamlValue::Mapping(_)) {
            return value;
        }
    }
    YamlValue::String(raw.to_string())
}

fn load_graph_config(path: &str, params: &BTreeMap<String, String>) -> Result<GraphConfig> {
    let mut substituter = ParameterSubstituter::new(params);
    let config = GraphConfig::from_yaml_file_with_transform(path, |_, text| {
        if !text.contains("${") && params.is_empty() {
            return Ok(text);
        }
        substituter.substitute_document(&text)
    })?;
    substituter.ensure_all_used()?;
    Ok(config)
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
    let parsed = match parse_graph_args(args, true) {
        Ok(parsed) => parsed,
        Err(error) => {
            eprintln!("{}", usage());
            eprintln!("lmflow: {error}");
            return ExitCode::from(2);
        }
    };
    let GraphArgs {
        path,
        json_output,
        dot_output,
        params,
    } = parsed;

    let plan = match load_graph_config(&path, &params).and_then(GraphPlan::build) {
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
        .filter(|name| is_user_visible_kernel(name))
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
    let parsed = match parse_graph_args(args, false) {
        Ok(parsed) => parsed,
        Err(error) => {
            eprintln!("{}", usage());
            eprintln!("lmflow: {error}");
            return ExitCode::from(2);
        }
    };
    run_graph(&parsed.path, parsed.json_output, &parsed.params)
}

fn run_graph(path: &str, json_output: bool, params: &BTreeMap<String, String>) -> ExitCode {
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
    let mut config = match load_graph_config(path, params) {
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
    if node.kernel != FILE_SOURCE && node.kernel != FILE_SINK {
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
            "builtin": node.r#type == "route" || !is_user_visible_kernel(&node.kernel),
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
    use super::{is_user_visible_kernel, mask_placeholders};

    #[test]
    fn internal_execution_primitives_are_not_user_kernels() {
        for name in ["__lmflow.route", "__lmflow.block", "__lmflow.future"] {
            assert!(!is_user_visible_kernel(name), "{name}");
        }
        for name in ["FileSource", "ImageRead", "__lmflowx.Custom"] {
            assert!(is_user_visible_kernel(name), "{name}");
        }
    }

    #[test]
    fn placeholder_masking_ignores_comments_but_preserves_flow_sequences() {
        let text = concat!(
            "value: café ${live} # ${commented}\n",
            "# Malformed placeholders are harmless: ${\n",
            "# Invalid keys are harmless too: ${not-valid}\n",
            "flow: [${port}]\n",
        );
        let (masked, prefix, keys) = mask_placeholders(text).unwrap();
        assert_eq!(keys, ["live", "port"]);
        assert!(masked.contains("café"));
        assert!(masked.contains("# ${commented}"));
        assert!(masked.contains("${not-valid}"));
        let document: serde_yaml::Value = serde_yaml::from_str(&masked).unwrap();
        assert_eq!(
            document["value"].as_str().unwrap(),
            format!("café {prefix}0__")
        );
        assert_eq!(
            document["flow"][0].as_str().unwrap(),
            format!("{prefix}1__")
        );
    }

    #[test]
    fn placeholder_masking_respects_quotes_and_block_scalars() {
        let text = concat!(
            "double: \"hash # ${one}\" # ${ignored}\n",
            "single: 'it''s ${two}' # ${ignored}\n",
            "plain: it's # ${ignored}\n",
            "block: |\n",
            "  # literal ${three}\n",
            "  \"quoted\" ${four}\n",
            "after: ${five}\n",
        );
        let (masked, _, keys) = mask_placeholders(text).unwrap();
        assert_eq!(keys, ["one", "two", "three", "four", "five"]);
        let document: serde_yaml::Value = serde_yaml::from_str(&masked).unwrap();
        assert!(document["block"].as_str().unwrap().contains("literal"));
        assert!(document["block"].as_str().unwrap().contains("quoted"));
        assert!(document["after"].as_str().is_some());
    }

    #[test]
    fn placeholder_masking_handles_multiline_quoted_scalars() {
        let text = concat!(
            "double: \"first\n",
            "  \\\" # ${one}\n",
            "  last\" # ${ignored}\n",
            "single: 'first\n",
            "  '' # ${two}\n",
            "  last' # ${ignored}\n",
            "flow: {\n",
            "  \"nested\":\" # ${four}\"\n",
            "}\n",
            "after: ${three}\n",
        );
        let (masked, _, keys) = mask_placeholders(text).unwrap();
        assert_eq!(keys, ["one", "two", "four", "three"]);
        let document: serde_yaml::Value = serde_yaml::from_str(&masked).unwrap();
        assert!(document["double"].as_str().unwrap().contains('#'));
        assert!(document["single"].as_str().unwrap().contains('#'));
        assert!(document["flow"]["nested"].as_str().unwrap().contains('#'));
        assert!(document["after"].as_str().is_some());
    }
}
