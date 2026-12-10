use std::env;
use std::path::PathBuf;

fn main() {
    println!("cargo:rerun-if-env-changed=LMFLOW_KERNELS_ARCHIVE");
    println!("cargo:rerun-if-env-changed=LMFLOW_CXX_RUNTIME");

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
