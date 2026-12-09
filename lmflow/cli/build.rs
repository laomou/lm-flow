use std::env;
use std::path::PathBuf;

fn env_list(name: &str) -> Vec<String> {
    match env::var(name) {
        Ok(value) if value.is_empty() => Vec::new(),
        Ok(value) => value
            .split('|')
            .filter(|entry| !entry.is_empty())
            .map(str::to_owned)
            .collect(),
        Err(env::VarError::NotPresent) => Vec::new(),
        Err(env::VarError::NotUnicode(_)) => {
            panic!("{name} must be valid UTF-8")
        }
    }
}

fn main() {
    println!("cargo:rerun-if-env-changed=LMFLOW_KERNELS_ARCHIVE");
    println!("cargo:rerun-if-env-changed=LMFLOW_CXX_RUNTIME");
    println!("cargo:rerun-if-env-changed=LMFLOW_NATIVE_LINK_LIBS");
    println!("cargo:rerun-if-env-changed=LMFLOW_NATIVE_LINK_SEARCH");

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
    } else if env::var("CARGO_CFG_TARGET_OS").as_deref() == Ok("macos") {
        println!("cargo:rustc-link-lib=static={library_name}");
        println!("cargo:rustc-link-arg=-Wl,-force_load,{}", archive.display());
    } else {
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

    for directory in env_list("LMFLOW_NATIVE_LINK_SEARCH") {
        println!("cargo:rustc-link-search=native={directory}");
    }
    for library in env_list("LMFLOW_NATIVE_LINK_LIBS") {
        let (kind, name) = library
            .split_once('=')
            .unwrap_or(("dylib", library.as_str()));
        assert!(
            matches!(kind, "dylib" | "static") && !name.is_empty(),
            "invalid LMFLOW_NATIVE_LINK_LIBS entry: {library}"
        );
        println!("cargo:rustc-link-lib={kind}={name}");
    }
}
