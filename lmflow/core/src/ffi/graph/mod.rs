//! C ABI:图:生命周期、输入口、poller/observer、内省
//!
//! 由 [`super`](../index.html) 的分节拆出 —— 见 `ffi/mod.rs` 的模块头注释,
//! 那里定义了整层的约定(catch_unwind 包裹、last_error、空指针检查、布局钉死)。
#![allow(clippy::missing_safety_doc)]

use std::collections::HashMap;
use std::ffi::c_void;
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::{Arc, Mutex, OnceLock};

use crate::graph::{Graph, Poller, State};
use crate::runtime;
use crate::status::Error;

use super::*;

mod diagnostics;
mod input_poller;
mod lifecycle;
mod observer;

pub use diagnostics::*;
pub use input_poller::*;
pub use lifecycle::*;
pub use observer::*;

/// `lmflow_graph_new` 先返回一个空槽,`init_from_yaml` 才真正建图。
///
/// 输入/输出句柄(`LMFlowInput*`/`LMFlowPoller*`)**不**由本槽持有 —— 它们是**调用方拥有**的:
/// `lmflow_graph_input`/`lmflow_graph_add_poller` 返回一个独立的 `Box::into_raw` 句柄,
/// 各自持一份 `Arc<GraphInner>`,须由调用方 `lmflow_input_free`/`lmflow_poller_free` 释放。
/// 这样即使先 `lmflow_graph_free` 了图,句柄内存依旧有效(其 Arc 撑着引擎),
/// 之后再用只会得到「图已结束」的错误,而不是 use-after-free。
#[derive(Default)]
pub struct GraphSlot {
    // Protect initialization and snapshot acquisition only; never hold this lock while
    // running graph operations that may block, pump work, or invoke callbacks.
    graph: std::sync::Mutex<Option<Graph>>,
}

fn graph_slots() -> &'static Mutex<HashMap<usize, Arc<GraphSlot>>> {
    static SLOTS: OnceLock<Mutex<HashMap<usize, Arc<GraphSlot>>>> = OnceLock::new();
    SLOTS.get_or_init(|| Mutex::new(HashMap::new()))
}

// Opaque handles are registry keys, never dereferenced. A call clones the slot's Arc
// while holding the registry lock; free removes the key, then drops its Arc outside the
// lock. In-flight calls therefore keep the slot alive without requiring caller-side
// synchronization between graph operations and lmflow_graph_free.
pub(super) fn new_slot() -> *mut LMFlowGraph {
    static NEXT_HANDLE: AtomicUsize = AtomicUsize::new(1);
    let Ok(handle_id) =
        NEXT_HANDLE.try_update(Ordering::Relaxed, Ordering::Relaxed, |id| id.checked_add(1))
    else {
        return std::ptr::null_mut();
    };
    let slot = Arc::new(GraphSlot::default());
    // The pointer is an opaque, monotonically unique token; it is never dereferenced.
    let handle = std::ptr::without_provenance_mut::<LMFlowGraph>(handle_id);
    graph_slots()
        .lock()
        .unwrap_or_else(|poisoned| poisoned.into_inner())
        .insert(handle_id, slot);
    handle
}

pub(super) fn free_slot(g: *mut LMFlowGraph) {
    if g.is_null() {
        return;
    }
    let slot = graph_slots()
        .lock()
        .unwrap_or_else(|poisoned| poisoned.into_inner())
        .remove(&(g as usize));
    // Graph shutdown can join workers; never run it while holding the registry lock.
    drop(slot);
}

fn slot(g: *mut LMFlowGraph) -> Option<Arc<GraphSlot>> {
    if g.is_null() {
        return None;
    }
    graph_slots()
        .lock()
        .unwrap_or_else(|poisoned| poisoned.into_inner())
        .get(&(g as usize))
        .cloned()
}

fn with_graph<F: FnOnce(&Graph) -> i32>(g: *mut LMFlowGraph, f: F) -> i32 {
    match graph_of(g) {
        Some(gr) => f(&gr),
        None => fail(Error::State("graph not yet initialized".into())),
    }
}

// Return an owned graph snapshot. The slot Arc and graph shutdown owner both outlive
// the operation, even when another thread removes the opaque handle from the registry.
pub(super) fn graph_of(g: *mut LMFlowGraph) -> Option<Graph> {
    let slot = slot(g)?;
    let graph = slot.graph.lock().ok()?.as_ref().map(Graph::snapshot);
    graph
}
