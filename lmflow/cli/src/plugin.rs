//! Runtime discovery and loading for out-of-tree LMFlow kernel plugins.
//!
//! Plugins are loaded only from the executable-adjacent kernels/ directory
//! and directories listed in LMFLOW_KERNEL_PATH. The current working
//! directory is deliberately never searched.

use std::cell::RefCell;
use std::ffi::{c_char, c_void, CStr};
use std::fs;
use std::path::{Path, PathBuf};

use libloading::Library;
use lmflow::ffi::LMFlowKernelVTable;
use lmflow::runtime::last_error;
use lmflow::status::code;

const PLUGIN_ABI_VERSION: u32 = 1;

thread_local! {
    static PLUGIN_ERROR: RefCell<Option<String>> = const { RefCell::new(None) };
}

#[repr(C)]
struct KernelPluginApi {
    struct_size: u32,
    abi_version: u32,
    register_kernel:
        unsafe extern "C" fn(*const c_char, *const LMFlowKernelVTable, *mut c_void, u32) -> i32,
    register_type: unsafe extern "C" fn(u64, *const c_char, usize, usize) -> i32,
    set_error: unsafe extern "C" fn(*const c_char),
}

type AbiVersionFn = unsafe extern "C" fn() -> u32;
type RegisterFn = unsafe extern "C" fn(*const KernelPluginApi) -> i32;

/// Loaded plugin handles. Registration vtables and function pointers remain
/// valid for as long as this value is alive.
pub struct PluginLibraries {
    _libraries: Vec<Library>,
}

unsafe extern "C" fn set_plugin_error(message: *const c_char) {
    if message.is_null() {
        return;
    }
    let message = CStr::from_ptr(message).to_string_lossy().into_owned();
    PLUGIN_ERROR.with(|slot| *slot.borrow_mut() = Some(message));
}

unsafe extern "C" fn register_kernel(
    name: *const c_char,
    vtable: *const LMFlowKernelVTable,
    factory: *mut c_void,
    language: u32,
) -> i32 {
    if name.is_null() || vtable.is_null() {
        set_plugin_error(c"kernel registration received a null name or vtable".as_ptr());
        return code::INVALID_ARG;
    }
    lmflow::ffi::lmflow_register_kernel_with_language(name, vtable, factory, language)
}

unsafe extern "C" fn register_type(
    type_id: u64,
    name: *const c_char,
    size: usize,
    align: usize,
) -> i32 {
    if name.is_null() {
        set_plugin_error(c"type registration received a null name".as_ptr());
        return code::INVALID_ARG;
    }
    lmflow::ffi::lmflow_register_type_descriptor(type_id, name, size, align)
}

fn is_plugin_file_for_os(path: &Path, os: &str) -> bool {
    let Some(file_name) = path.file_name().and_then(|name| name.to_str()) else {
        return false;
    };
    if os == "windows" {
        file_name.to_ascii_lowercase().ends_with(".dll")
    } else if os == "macos" {
        file_name.to_ascii_lowercase().ends_with(".dylib")
    } else {
        file_name.ends_with(".so") || file_name.contains(".so.")
    }
}

fn is_plugin_file(path: &Path) -> bool {
    is_plugin_file_for_os(path, std::env::consts::OS)
}

fn plugin_directories() -> Vec<PathBuf> {
    let mut directories = Vec::new();
    if let Ok(executable) = std::env::current_exe() {
        if let Some(parent) = executable.parent() {
            directories.push(parent.join("kernels"));
        }
    }
    if let Some(value) = std::env::var_os("LMFLOW_KERNEL_PATH") {
        // Empty PATH components otherwise resolve to the current directory.
        directories
            .extend(std::env::split_paths(&value).filter(|path| !path.as_os_str().is_empty()));
    }
    directories
}

fn discover_plugin_paths() -> Result<Vec<PathBuf>, String> {
    let mut seen = std::collections::BTreeSet::new();
    let mut plugins = Vec::new();

    for directory in plugin_directories() {
        let entries = match fs::read_dir(&directory) {
            Ok(entries) => entries,
            Err(error) if error.kind() == std::io::ErrorKind::NotFound => continue,
            Err(error) => {
                return Err(format!(
                    "cannot read kernel plugin directory {}: {error}",
                    directory.display()
                ))
            }
        };
        for entry in entries {
            let entry = entry.map_err(|error| {
                format!("cannot read entry in {}: {error}", directory.display())
            })?;
            let path = entry.path();
            if !path.is_file() || !is_plugin_file(&path) {
                continue;
            }
            let canonical = fs::canonicalize(&path)
                .map_err(|error| format!("cannot resolve {}: {error}", path.display()))?;
            if seen.insert(canonical.clone()) {
                plugins.push(canonical);
            }
        }
    }

    plugins.sort();
    Ok(plugins)
}

fn load_one(path: &Path, libraries: &mut Vec<Library>) -> Result<(), String> {
    let library = unsafe { Library::new(path) }
        .map_err(|error| format!("cannot load kernel plugin {}: {error}", path.display()))?;

    let abi_version = unsafe {
        library
            .get::<AbiVersionFn>(b"lmflow_kernel_plugin_abi_version\0")
            .map_err(|error| {
                format!(
                    "kernel plugin {} does not export lmflow_kernel_plugin_abi_version: {error}",
                    path.display()
                )
            })?
    };
    let register = unsafe {
        library
            .get::<RegisterFn>(b"lmflow_kernel_plugin_register\0")
            .map_err(|error| {
                format!(
                    "kernel plugin {} does not export lmflow_kernel_plugin_register: {error}",
                    path.display()
                )
            })?
    };

    let version = unsafe { abi_version() };
    if version != PLUGIN_ABI_VERSION {
        return Err(format!(
            "kernel plugin {} has ABI version {version}, expected {PLUGIN_ABI_VERSION}",
            path.display()
        ));
    }

    last_error::take();
    PLUGIN_ERROR.with(|slot| *slot.borrow_mut() = None);
    let api = KernelPluginApi {
        struct_size: std::mem::size_of::<KernelPluginApi>() as u32,
        abi_version: PLUGIN_ABI_VERSION,
        register_kernel,
        register_type,
        set_error: set_plugin_error,
    };
    let status = unsafe { register(&api) };
    if status != code::OK {
        let detail = PLUGIN_ERROR.with(|slot| slot.borrow_mut().take());
        let detail = detail.or_else(|| {
            let message = last_error::take();
            (!message.is_empty()).then_some(message)
        });
        let detail = detail.unwrap_or_else(|| "no diagnostic provided".to_string());
        return Err(format!(
            "kernel plugin {} failed to register (status {status}): {detail}",
            path.display()
        ));
    }

    libraries.push(library);
    Ok(())
}

pub fn load_kernel_plugins() -> Result<PluginLibraries, String> {
    let mut libraries = Vec::new();
    for path in discover_plugin_paths()? {
        load_one(&path, &mut libraries)?;
    }
    Ok(PluginLibraries {
        _libraries: libraries,
    })
}

#[cfg(test)]
mod tests {
    use super::is_plugin_file_for_os;
    use std::path::Path;

    #[test]
    fn recognizes_platform_plugin_suffixes() {
        assert!(is_plugin_file_for_os(
            Path::new("liblmflow_audio.so"),
            "linux"
        ));
        assert!(is_plugin_file_for_os(
            Path::new("liblmflow_audio.so.1"),
            "linux"
        ));
        assert!(is_plugin_file_for_os(
            Path::new("liblmflow_audio.dylib"),
            "macos"
        ));
        assert!(is_plugin_file_for_os(
            Path::new("lmflow_audio.DLL"),
            "windows"
        ));
        assert!(!is_plugin_file_for_os(Path::new("lmflow_audio.a"), "linux"));
        assert!(!is_plugin_file_for_os(Path::new("README.md"), "linux"));
    }
}
