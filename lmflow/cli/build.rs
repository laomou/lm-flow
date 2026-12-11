use std::env;
use std::fs;
use std::path::{Path, PathBuf};

fn values_from_env(name: &str) -> Vec<String> {
    env::var_os(name)
        .map(|value| {
            value
                .to_string_lossy()
                .split_whitespace()
                .map(str::to_owned)
                .collect()
        })
        .unwrap_or_default()
}

fn values_from_file(name: &str) -> Option<Vec<String>> {
    let path = env::var_os(name)?;
    let content = std::fs::read_to_string(&path)
        .unwrap_or_else(|error| panic!("failed to read {name}: {error}"));
    Some(
        content
            .lines()
            .map(|line| line.trim_end_matches('\r').to_owned())
            .filter(|line| !line.is_empty())
            .collect(),
    )
}

fn ffmpeg_values(env_name: &str, file_env_name: &str) -> Vec<String> {
    values_from_file(file_env_name).unwrap_or_else(|| values_from_env(env_name))
}

fn exported_abi_symbols(header: &str) -> Vec<String> {
    let mut symbols = Vec::new();
    for line in header.lines() {
        let line = line.trim();
        if line.starts_with("/*") || line.starts_with('*') || line.starts_with("//") {
            continue;
        }
        let Some(start) = line.find("lmflow_") else {
            continue;
        };
        let candidate = &line[start..];
        let Some(end) = candidate.find('(') else {
            continue;
        };
        let name = &candidate[..end];
        if name
            .bytes()
            .all(|byte| byte.is_ascii_lowercase() || byte.is_ascii_digit() || byte == b'_')
        {
            symbols.push(name.to_string());
        }
    }
    symbols.sort();
    symbols.dedup();
    symbols
}

fn export_host_abi() {
    let manifest = PathBuf::from(env::var_os("CARGO_MANIFEST_DIR").unwrap());
    let header = manifest.join("../include/lmflow/flow.h");
    println!("cargo:rerun-if-changed={}", header.display());
    let header = fs::read_to_string(&header)
        .unwrap_or_else(|error| panic!("cannot read {}: {error}", header.display()));
    let symbols = exported_abi_symbols(&header);
    assert!(
        symbols
            .iter()
            .any(|symbol| symbol == "lmflow_register_kernel_with_language"),
        "flow.h did not expose kernel registration"
    );

    let out_dir = PathBuf::from(env::var_os("OUT_DIR").unwrap());
    match env::var("CARGO_CFG_TARGET_OS").as_deref() {
        Ok("linux") => {
            let script = out_dir.join("lmflow_host.exports");
            fs::write(&script, "{\n  global: lmflow_*;\n  local: *;\n};\n").unwrap();
            println!(
                "cargo:rustc-link-arg=-Wl,--version-script={}",
                script.display()
            );
            println!("cargo:rustc-link-arg=-Wl,--export-dynamic");
        }
        Ok("macos") => {
            let list = out_dir.join("lmflow_host.exports");
            let contents = symbols
                .iter()
                .map(|symbol| format!("_{symbol}\n"))
                .collect::<String>();
            fs::write(&list, contents).unwrap();
            println!(
                "cargo:rustc-link-arg=-Wl,-exported_symbols_list,{}",
                list.display()
            );
        }
        Ok("windows") => {
            let definition = out_dir.join("lmflow_host.def");
            let mut contents = String::from("EXPORTS\n");
            for symbol in symbols {
                contents.push_str(&format!("  {symbol}\n"));
            }
            fs::write(&definition, contents).unwrap();
            println!("cargo:rustc-link-arg=/DEF:{}", definition.display());
            if let Some(import_library) = env::var_os("LMFLOW_CLI_IMPORT_LIB") {
                println!(
                    "cargo:rustc-link-arg=/IMPLIB:{}",
                    PathBuf::from(import_library).display()
                );
            }
            println!("cargo:rerun-if-env-changed=LMFLOW_CLI_IMPORT_LIB");
        }
        _ => {}
    }
}

fn main() {
    println!("cargo:rerun-if-env-changed=LMFLOW_KERNELS_ARCHIVE");
    println!("cargo:rerun-if-env-changed=LMFLOW_CXX_RUNTIME");
    println!("cargo:rerun-if-env-changed=LMFLOW_FFMPEG_LIBS");
    println!("cargo:rerun-if-env-changed=LMFLOW_FFMPEG_SEARCH");
    println!("cargo:rerun-if-env-changed=LMFLOW_FFMPEG_LIBS_FILE");
    println!("cargo:rerun-if-env-changed=LMFLOW_FFMPEG_SEARCH_FILE");
    for file_env_name in ["LMFLOW_FFMPEG_SEARCH_FILE", "LMFLOW_FFMPEG_LIBS_FILE"] {
        if let Some(path) = env::var_os(file_env_name) {
            println!("cargo:rerun-if-changed={}", Path::new(&path).display());
        }
    }

    for dir in ffmpeg_values("LMFLOW_FFMPEG_SEARCH", "LMFLOW_FFMPEG_SEARCH_FILE") {
        println!("cargo:rustc-link-search=native={dir}");
    }
    for lib in ffmpeg_values("LMFLOW_FFMPEG_LIBS", "LMFLOW_FFMPEG_LIBS_FILE") {
        let path = Path::new(&lib);
        if path.components().count() > 1 || path.extension().is_some() {
            println!("cargo:rustc-link-arg={lib}");
        } else if let Some(name) = lib.strip_prefix("-l") {
            println!("cargo:rustc-link-lib=dylib={name}");
        } else {
            println!("cargo:rustc-link-lib=dylib={lib}");
        }
    }

    export_host_abi();

    let Some(archive) = env::var_os("LMFLOW_KERNELS_ARCHIVE") else {
        return;
    };
    let archive = PathBuf::from(archive);
    assert!(
        archive.is_file(),
        "LMFLOW_KERNELS_ARCHIVE does not point to a file: {}",
        archive.display()
    );

    let parent = archive
        .parent()
        .filter(|path| !path.as_os_str().is_empty())
        .unwrap_or_else(|| std::path::Path::new("."));
    let file_name = archive
        .file_name()
        .and_then(|name| name.to_str())
        .unwrap_or_else(|| panic!("LMFLOW_KERNELS_ARCHIVE must have a UTF-8 filename"));
    let stem = archive
        .file_stem()
        .and_then(|name| name.to_str())
        .unwrap_or_else(|| panic!("LMFLOW_KERNELS_ARCHIVE must have a UTF-8 filename"));
    let library_name = stem
        .strip_prefix("lib")
        .filter(|name| !name.is_empty())
        .unwrap_or(stem);
    assert!(
        !library_name.is_empty(),
        "could not derive a library name from {file_name}"
    );

    println!("cargo:rerun-if-changed={}", archive.display());
    println!("cargo:rustc-link-search=native={}", parent.display());

    if env::var("CARGO_CFG_TARGET_OS").as_deref() == Ok("windows") {
        println!("cargo:rustc-link-lib=static={library_name}");
        println!("cargo:rustc-link-arg=/WHOLEARCHIVE:{}", archive.display());
    } else {
        // Cargo maps `+whole-archive` to the platform linker’s force-load
        // mechanism. On macOS this must be the only archive reference: a
        // separate `-l` followed by `-force_load` can leave registration
        // objects out of the CLI.
        println!("cargo:rustc-link-lib=static:+whole-archive={library_name}");
    }

    if let Some(runtime) = env::var_os("LMFLOW_CXX_RUNTIME") {
        let runtime = runtime
            .to_str()
            .unwrap_or_else(|| panic!("LMFLOW_CXX_RUNTIME must be valid UTF-8"));
        assert!(
            !runtime.is_empty(),
            "LMFLOW_CXX_RUNTIME must not be empty when set"
        );
        println!("cargo:rustc-link-lib=dylib={runtime}");
    }
}
