use std::env;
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
