//! C ABI 冒烟测试:**完全按 C 调用方的方式**驱动引擎。
//!
//! 这是 `docs/design.md` 里「边界①」的覆盖。刻意只用 `extern "C"` 函数与
//! `LMFlowPacket` 裸结构体,不碰任何 Rust 侧便利 API —— 因为外部 C/C++/Python
//! 宿主看到的就只有这些。`examples/cpp/hello_world/hello_world_host.cc` 的逻辑与此一致。

mod common;

use std::ffi::{c_char, c_void, CStr, CString};
use std::sync::{
    atomic::{AtomicBool, AtomicUsize, Ordering},
    mpsc, Arc, Barrier, Condvar, Mutex, Once,
};
use std::time::Duration;

use lmflow::ffi::*;
use lmflow::packet::type_id;
use lmflow::{register_kernel, Kernel, KernelContract, KernelCtx};

#[test]
fn graph_last_error_buffer_survives_graph_free() {
    let graph = lmflow_graph_new();
    assert!(!graph.is_null());
    let error = unsafe { lmflow_graph_last_error(graph) };
    assert!(!error.is_null());
    let snapshot = unsafe { CStr::from_ptr(error) }.to_owned();

    unsafe { lmflow_graph_free(graph) };

    assert_eq!(
        unsafe { CStr::from_ptr(error) }.to_bytes(),
        snapshot.to_bytes()
    );
}

#[test]
fn graph_free_racing_with_c_abi_lookups_keeps_in_flight_slots_alive() {
    register_test_kernels();
    let yaml = CString::new(
        "nodes:\n  - { name: n, kernel: CAbiI64Pass, input_ports: [in], output_ports: [out] }\ninput_ports: [in]\noutput_ports: [out]\n",
    )
    .unwrap();
    for _ in 0..64 {
        let graph = lmflow_graph_new();
        assert!(!graph.is_null());
        assert_eq!(
            unsafe { lmflow_graph_init_from_yaml(graph, yaml.as_ptr()) },
            0
        );

        let handle = graph as usize;
        let barrier = Arc::new(Barrier::new(2));
        let worker_barrier = barrier.clone();
        let free_done = Arc::new(AtomicBool::new(false));
        let worker_free_done = free_done.clone();
        let worker = std::thread::spawn(move || {
            let graph = handle as *mut LMFlowGraph;
            // Ensure the worker has entered the C ABI before free races with later lookups.
            let _ = unsafe { lmflow_graph_state(graph) };
            worker_barrier.wait();
            while !worker_free_done.load(Ordering::Acquire) {
                let _ = unsafe { lmflow_graph_state(graph) };
                std::hint::spin_loop();
            }
            for _ in 0..256 {
                let _ = unsafe { lmflow_graph_state(graph) };
            }
        });

        barrier.wait();
        unsafe { lmflow_graph_free(graph) };
        free_done.store(true, Ordering::Release);
        worker
            .join()
            .expect("concurrent graph lookup worker panicked");
        // Once removed, the stale opaque value is only a registry key and resolves safely.
        assert_eq!(unsafe { lmflow_graph_state(graph) }, 0);

        // A later allocation must not reuse a stale opaque token (ABA protection).
        let next = lmflow_graph_new();
        assert!(!next.is_null());
        assert_ne!(graph, next);
        unsafe { lmflow_graph_free(next) };
    }
}

#[test]
fn graph_free_waits_for_running_kernel_before_returning() {
    register_test_kernels();
    *CABI_BLOCK_STATE.lock().unwrap() = (false, false);

    let graph = lmflow_graph_new();
    let yaml = cs(
        "executors:\n  - { name: manual, type: DelegatingExecutor }\nnodes:\n  - { name: n, kernel: CAbiBlockingPass, executor: manual, input_ports: [in], output_ports: [out] }\ninput_ports: [in]\noutput_ports: [out]\n",
    );
    let input = unsafe {
        assert!(!graph.is_null());
        assert_eq!(lmflow_graph_init_from_yaml(graph, yaml.as_ptr()), 0);
        assert_eq!(lmflow_graph_start(graph), 0);
        let input = lmflow_graph_input(graph, c"in".as_ptr());
        assert!(!input.is_null());
        assert_eq!(lmflow_input_send(input, lmflow_packet_from_i64(1, 0)), 0);
        input
    };

    let pump_handle = graph as usize;
    let pumper = std::thread::spawn(move || {
        unsafe { lmflow_graph_pump_step(pump_handle as *mut LMFlowGraph) };
    });

    let entered = {
        let state = CABI_BLOCK_STATE.lock().unwrap();
        let (state, _) = CABI_BLOCK_CHANGED
            .wait_timeout_while(state, Duration::from_secs(2), |state| !state.0)
            .unwrap();
        state.0
    };

    let wait_handle = graph as usize;
    let (wait_tx, wait_rx) = mpsc::channel();
    let waiter = std::thread::spawn(move || {
        let status =
            unsafe { lmflow_graph_wait_done_timeout(wait_handle as *mut LMFlowGraph, 500) };
        wait_tx.send(status).unwrap();
    });
    // Give the waiter time to enter the graph before free removes the handle.
    std::thread::sleep(Duration::from_millis(50));

    let free_handle = graph as usize;
    let (free_tx, free_rx) = mpsc::channel();
    let freer = std::thread::spawn(move || {
        unsafe { lmflow_graph_free(free_handle as *mut LMFlowGraph) };
        free_tx.send(()).unwrap();
    });
    std::thread::sleep(Duration::from_millis(50));
    let free_returned_early = free_rx.recv_timeout(Duration::from_millis(30)).is_ok();
    let wait_status = wait_rx.recv_timeout(Duration::from_secs(2));

    {
        let mut state = CABI_BLOCK_STATE.lock().unwrap();
        state.1 = true;
        CABI_BLOCK_CHANGED.notify_all();
    }
    pumper.join().expect("graph pumper panicked");
    waiter.join().expect("graph waiter panicked");
    freer.join().expect("graph freer panicked");
    let free_returned = free_rx.recv_timeout(Duration::from_secs(1)).is_ok();

    assert_eq!(
        wait_status,
        Ok(lmflow::status::code::TIMEOUT),
        "an in-flight wait must time out while free is waiting for the kernel"
    );
    assert!(entered, "blocking kernel did not start");
    assert!(
        !free_returned_early,
        "lmflow_graph_free returned before the running kernel finished"
    );
    assert!(
        free_returned,
        "lmflow_graph_free did not finish after release"
    );
    unsafe {
        assert_ne!(
            lmflow_input_send(input, make_int_packet(2, 1)),
            0,
            "an input retained across free must reject sends after free returns"
        );
        lmflow_input_free(input);
    }
}

#[derive(Default)]
struct CAbiI64Pass;

impl Kernel for CAbiI64Pass {
    fn get_contract(contract: &mut KernelContract) {
        contract.input_type(0, type_id::I64);
        contract.output_type(0, type_id::I64);
    }

    fn process(&mut self, context: &mut KernelCtx) -> lmflow::Result<()> {
        context.forward(0, 0)
    }
}

static CABI_BLOCK_STATE: Mutex<(bool, bool)> = Mutex::new((false, false));
static CABI_BLOCK_CHANGED: Condvar = Condvar::new();

#[derive(Default)]
struct CAbiBlockingPass;

impl Kernel for CAbiBlockingPass {
    fn get_contract(contract: &mut KernelContract) {
        contract.input_type(0, type_id::I64);
        contract.output_type(0, type_id::I64);
    }

    fn process(&mut self, context: &mut KernelCtx) -> lmflow::Result<()> {
        let mut state = CABI_BLOCK_STATE.lock().unwrap();
        state.0 = true;
        CABI_BLOCK_CHANGED.notify_all();
        while !state.1 {
            state = CABI_BLOCK_CHANGED.wait(state).unwrap();
        }
        context.forward(0, 0)
    }
}

#[derive(Default)]
struct CAbiBufferPoolProbe;

static BUFFER_POOL_PROBE: AtomicUsize = AtomicUsize::new(0);

impl Kernel for CAbiBufferPoolProbe {
    fn get_contract(contract: &mut KernelContract) {
        contract.input_type(0, type_id::I64);
    }

    fn process(&mut self, _context: &mut KernelCtx) -> lmflow::Result<()> {
        unsafe {
            let shape = [4096i64];
            let mut first_view = LMFlowBuffer::default();
            let mut first =
                lmflow_packet_new_buffer_uninit(1, shape.as_ptr(), 0, 0, &mut first_view);
            if first.owner.is_null() {
                BUFFER_POOL_PROBE.store(1, Ordering::SeqCst);
                return Ok(());
            }
            std::ptr::write_bytes(first_view.data, 0xa5, shape[0] as usize);
            let first_data = first_view.data;
            lmflow_packet_drop(&mut first);

            let mut second_view = LMFlowBuffer::default();
            let mut second = lmflow_packet_new_buffer(1, shape.as_ptr(), 0, 1, &mut second_view);
            if second.owner.is_null() {
                BUFFER_POOL_PROBE.store(2, Ordering::SeqCst);
                return Ok(());
            }
            let reused = second_view.data == first_data;
            let zeroed =
                std::slice::from_raw_parts(second_view.data as *const u8, shape[0] as usize)
                    .iter()
                    .all(|byte| *byte == 0);
            lmflow_packet_drop(&mut second);
            BUFFER_POOL_PROBE.store(
                if reused && zeroed {
                    3
                } else if reused {
                    4
                } else {
                    5
                },
                Ordering::SeqCst,
            );
        }
        Ok(())
    }
}

fn register_test_kernels() {
    common::register_test_kernels();
    static ONCE: Once = Once::new();
    ONCE.call_once(|| {
        register_kernel::<CAbiI64Pass>("CAbiI64Pass").unwrap();
        register_kernel::<CAbiBlockingPass>("CAbiBlockingPass").unwrap();
        register_kernel::<CAbiBufferPoolProbe>("CAbiBufferPoolProbe").unwrap();
    });
}

fn cs(s: &str) -> CString {
    CString::new(s).unwrap()
}

unsafe fn last_error() -> String {
    CStr::from_ptr(lmflow_last_error())
        .to_string_lossy()
        .into_owned()
}

#[test]
fn packet_metadata_management_through_c_abi() {
    unsafe {
        let mut packet = lmflow_packet_from_i64(7, 0);
        assert_eq!(
            lmflow_packet_set_metadata_f64(&mut packet, cs("confidence").as_ptr(), 0.9),
            0
        );
        assert_eq!(
            lmflow_packet_set_metadata_str(
                &mut packet,
                cs("category").as_ptr(),
                cs("person").as_ptr()
            ),
            0
        );
        assert!(lmflow_packet_has_metadata(
            &packet,
            cs("confidence").as_ptr()
        ));
        assert_eq!(lmflow_packet_metadata_count(&packet), 2);
        let keys = (0..2)
            .map(|index| {
                CStr::from_ptr(lmflow_packet_metadata_key_at(&packet, index))
                    .to_string_lossy()
                    .into_owned()
            })
            .collect::<Vec<_>>();
        assert_eq!(keys, vec!["category", "confidence"]);
        assert!(lmflow_packet_remove_metadata(
            &mut packet,
            cs("category").as_ptr()
        ));
        assert!(!lmflow_packet_has_metadata(
            &packet,
            cs("category").as_ptr()
        ));
        lmflow_packet_drop(&mut packet);
    }
}

/// C 调用方自建包:owner=NULL + 自备 drop_fn(所有权在提交时移交引擎)。
unsafe extern "C" fn drop_boxed_i32(p: *mut c_void) {
    drop(Box::from_raw(p as *mut i32));
}

struct AdoptedBufferOwner {
    bytes: Vec<u8>,
    releases: Arc<AtomicUsize>,
}

struct SendPacket(LMFlowPacket);
// Engine-held packets are immutable from the C ABI's perspective and PacketBody
// uses internal synchronization, so shared test handles may be read concurrently.
unsafe impl Send for SendPacket {}
unsafe impl Sync for SendPacket {}

impl SendPacket {
    unsafe fn drop_packet(self) {
        let mut packet = self.0;
        lmflow_packet_drop(&mut packet);
    }
}

unsafe extern "C" fn release_adopted_buffer(user_data: *mut c_void) {
    let owner = Box::from_raw(user_data as *mut AdoptedBufferOwner);
    owner.releases.fetch_add(1, Ordering::SeqCst);
}

fn adopted_u8_buffer(
    bytes: Vec<u8>,
    shape: [i64; 8],
    strides: [i64; 8],
    ndim: i32,
    readonly: bool,
) -> (LMFlowBuffer, *mut c_void, Arc<AtomicUsize>) {
    let releases = Arc::new(AtomicUsize::new(0));
    let mut owner = Box::new(AdoptedBufferOwner {
        bytes,
        releases: releases.clone(),
    });
    let buffer = LMFlowBuffer {
        data: owner.bytes.as_mut_ptr() as *mut c_void,
        shape,
        strides,
        ndim,
        dtype: 0,
        flags: u32::from(readonly),
        ..Default::default()
    };
    (buffer, Box::into_raw(owner) as *mut c_void, releases)
}

unsafe extern "C" fn c_contract_error(_factory: *mut c_void, contract: *mut LMFlowContract) {
    lmflow_contract_set_error(contract, c"C GetContract marker".as_ptr());
}

unsafe extern "C" fn c_contract_process(_self: *mut c_void, _context: *mut LMFlowContext) -> i32 {
    0
}

fn make_int_packet(v: i32, ts: i64) -> LMFlowPacket {
    LMFlowPacket {
        payload: Box::into_raw(Box::new(v)) as *mut c_void,
        type_id: 0, // 不声明类型 —— 与 PassThrough 的 SetAny 契约相容
        timestamp: ts,
        owner: std::ptr::null_mut(),
        drop_fn: Some(drop_boxed_i32),
    }
}

// 不写 executors —— 走**默认执行器**(按 CPU 核数开线程的线程池),也就是绝大多数
// 宿主的实际配置。委托执行器另有专门用例(见 tests/concurrency.rs)。
const CONFIG: &str = r#"
nodes:
  - name: "n1"
    kernel: "PassThrough"
    input_ports: ["in"]
    output_ports: ["mid"]
  - name: "n2"
    kernel: "PassThrough"
    input_ports: ["mid"]
    output_ports: ["out"]
input_ports: ["in"]
output_ports: ["out"]
"#;

#[test]
fn c_get_contract_failure_rejects_graph_build() {
    unsafe {
        let vtable = LMFlowKernelVTable {
            create: None,
            get_contract: Some(c_contract_error),
            open: None,
            process: Some(c_contract_process),
            close: None,
            destroy: None,
        };
        assert_eq!(
            lmflow_register_kernel(c"CFailingContract".as_ptr(), &vtable, std::ptr::null_mut(),),
            0
        );
    }
    let error = lmflow::Graph::from_yaml(
        r#"
nodes:
  - { name: bad, kernel: CFailingContract, input_ports: [in], output_ports: [] }
input_ports: [in]
"#,
    )
    .unwrap_err();
    assert!(error.to_string().contains("C GetContract marker"));
}

#[test]
fn abi_version_and_handshake() {
    assert_eq!(
        lmflow_abi_version(),
        4,
        "matches LMFLOW_ABI_VERSION in include/flow.h"
    );
}

#[test]
fn custom_type_descriptor_registration_is_strict_and_queryable() {
    let name = cs("lmflow.test.CAbiDescriptor");
    let conflicting_name = cs("lmflow.test.CAbiDescriptorConflict");
    let type_id = unsafe { lmflow_type_id(name.as_ptr()) };

    unsafe {
        assert_ne!(type_id, 0, "{}", last_error());
        assert_eq!(
            lmflow_register_type_descriptor(type_id, name.as_ptr(), 24, 8),
            0,
            "{}",
            last_error()
        );
        assert_eq!(
            lmflow_register_type_descriptor(type_id, name.as_ptr(), 24, 8),
            0,
            "identical registration must be idempotent"
        );
        assert_eq!(lmflow_type_size(type_id), 24);
        assert_eq!(lmflow_type_align(type_id), 8);
        assert_eq!(
            CStr::from_ptr(lmflow_type_name(type_id)).to_str().unwrap(),
            "lmflow.test.CAbiDescriptor"
        );

        assert_ne!(
            lmflow_register_type_descriptor(type_id, name.as_ptr(), 32, 8),
            0,
            "same id/name with a different layout must fail"
        );
        assert!(last_error().contains("already registered"));

        assert_ne!(
            lmflow_register_type_descriptor(type_id, conflicting_name.as_ptr(), 24, 8),
            0,
            "same id with a different name must fail"
        );
        assert!(last_error().contains("stable-name id"));
    }
}

#[test]
fn custom_type_descriptor_rejects_noncanonical_id() {
    let name = cs("lmflow.test.CAbiNonCanonical");
    let type_id = unsafe { lmflow_type_id(name.as_ptr()) };
    unsafe {
        assert_ne!(
            lmflow_register_type_descriptor(type_id + 1, name.as_ptr(), 16, 8),
            0
        );
    }
    let message = unsafe { last_error() };
    assert!(message.contains("stable-name id"), "{message}");
    assert!(message.contains(&type_id.to_string()), "{message}");
}

#[test]
fn kernel_runner_drives_registered_kernel_through_c_abi() {
    register_test_kernels();
    unsafe {
        let name = cs("CAbiI64Pass");
        let runner = lmflow_kernel_runner_new(name.as_ptr(), 1, 1);
        assert!(!runner.is_null(), "{}", last_error());
        assert_eq!(lmflow_kernel_runner_start(runner), 0);
        assert_eq!(
            lmflow_kernel_runner_add_input(runner, 0, lmflow_packet_from_i64(12, 9)),
            0
        );
        assert_eq!(lmflow_kernel_runner_process(runner, 9), 0);
        assert_eq!(
            lmflow_kernel_runner_try_next(runner, 0, std::ptr::null_mut()),
            lmflow::status::code::INVALID_ARG
        );
        assert!(last_error().contains("output packet pointer is null"));
        let mut output = LMFlowPacket::default();
        assert_eq!(lmflow_kernel_runner_try_next(runner, 0, &mut output), 0);
        assert_eq!(*(output.payload as *const i64), 12);
        assert_eq!(output.timestamp, 9);
        lmflow_packet_drop(&mut output);
        assert_eq!(lmflow_kernel_runner_close(runner), 0);
        lmflow_kernel_runner_free(runner);
    }
}

fn test_context(options: &str) -> lmflow::context::Context {
    use lmflow::context::{Context, Options};
    use lmflow::kernel::PortTable;
    use lmflow::packet::Packet;
    use lmflow::runtime::GraphShared;

    let value: serde_yaml::Value = serde_yaml::from_str(options).unwrap();
    let ports = Arc::new(PortTable::build(&["in".to_string()], "test").unwrap());
    Context::new(
        "test".into(),
        "Test".into(),
        ports.clone(),
        ports,
        Arc::new(Options::new(value)),
        Arc::new(std::collections::BTreeMap::<String, Packet>::new()),
        Arc::new(GraphShared::new(
            lmflow::config::GraphConfig::from_yaml("nodes: []").unwrap(),
        )),
    )
}

#[test]
fn required_option_accessors_reject_null_output_pointers() {
    let context = test_context("i: 7\nf: 1.5\nb: true\ns: hello\n");
    let c = &context as *const _ as *const LMFlowContext;
    let present_i = cs("i");
    let present_f = cs("f");
    let present_b = cs("b");
    let missing = cs("missing");
    let text = cs("s");

    unsafe {
        assert_eq!(
            lmflow_ctx_require_option_i64(c, present_i.as_ptr(), std::ptr::null_mut()),
            lmflow::status::code::INVALID_ARG
        );
        assert!(last_error().contains("output pointer is null"));
        assert_eq!(
            lmflow_ctx_require_option_i64(c, missing.as_ptr(), std::ptr::null_mut()),
            lmflow::status::code::INVALID_ARG
        );
        assert!(last_error().contains("output pointer is null"));

        assert_eq!(
            lmflow_ctx_require_option_f64(c, present_f.as_ptr(), std::ptr::null_mut()),
            lmflow::status::code::INVALID_ARG
        );
        assert!(last_error().contains("output pointer is null"));
        assert_eq!(
            lmflow_ctx_require_option_f64(c, missing.as_ptr(), std::ptr::null_mut()),
            lmflow::status::code::INVALID_ARG
        );
        assert!(last_error().contains("output pointer is null"));

        assert_eq!(
            lmflow_ctx_require_option_bool(c, present_b.as_ptr(), std::ptr::null_mut()),
            lmflow::status::code::INVALID_ARG
        );
        assert!(last_error().contains("output pointer is null"));
        assert_eq!(
            lmflow_ctx_require_option_bool(c, missing.as_ptr(), std::ptr::null_mut()),
            lmflow::status::code::INVALID_ARG
        );
        assert!(last_error().contains("output pointer is null"));

        let mut string_out = std::ptr::null();
        assert_eq!(
            lmflow_ctx_require_option_str(c, text.as_ptr(), std::ptr::null_mut()),
            lmflow::status::code::INVALID_ARG
        );
        assert!(last_error().contains("output pointer is null"));
        assert_eq!(
            lmflow_ctx_require_option_str(c, missing.as_ptr(), std::ptr::null_mut()),
            lmflow::status::code::INVALID_ARG
        );
        assert!(last_error().contains("output pointer is null"));
        assert_eq!(
            lmflow_ctx_require_option_str(c, text.as_ptr(), &mut string_out),
            0
        );
        assert_eq!(CStr::from_ptr(string_out).to_str().unwrap(), "hello");
    }
}

#[test]
fn bounded_poller_exposes_drop_policy_and_watermark_accounting() {
    common::register_test_kernels();
    unsafe {
        let graph = lmflow_graph_new();
        let yaml = cs(r#"
nodes:
  - { name: pass, kernel: PassThrough, input_ports: [in], output_ports: [out] }
input_ports: [in]
output_ports: [out]
"#);
        assert_eq!(lmflow_graph_init_from_yaml(graph, yaml.as_ptr()), 0);
        let output = cs("out");
        let poller =
            lmflow_graph_add_poller_bounded(graph, output.as_ptr(), 1, LMFLOW_POLLER_DROP_OLDEST);
        assert!(!poller.is_null(), "{}", last_error());
        assert_eq!(lmflow_graph_start(graph), 0);
        let input_name = cs("in");
        let input = lmflow_graph_input(graph, input_name.as_ptr());

        assert_eq!(lmflow_input_send(input, make_int_packet(1, 1)), 0);
        assert_eq!(lmflow_graph_wait_until_idle(graph), 0);
        assert_eq!(lmflow_input_send(input, make_int_packet(2, 2)), 0);
        assert_eq!(lmflow_graph_wait_until_idle(graph), 0);
        assert_eq!(lmflow_graph_total_queued(graph), 1);
        assert_eq!(lmflow_poller_dropped_count(poller), 1);
        let mut packet = LMFlowPacket::default();
        assert_eq!(lmflow_poller_next_status(poller, &mut packet), 0);
        assert_eq!(*(packet.payload as *const i32), 2);
        lmflow_packet_drop(&mut packet);
        assert_eq!(lmflow_graph_total_queued(graph), 0);

        lmflow_graph_close_all_inputs(graph);
        assert_eq!(lmflow_graph_wait_done(graph), 0);
        lmflow_input_free(input);
        lmflow_poller_free(poller);
        lmflow_graph_free(graph);
    }
}

/// 与 examples/cpp/hello_world/hello_world_host.cc 等价的完整流程。
#[test]
fn full_pipeline_through_c_abi() {
    common::register_test_kernels();
    unsafe {
        let g = lmflow_graph_new();
        assert!(!g.is_null());

        let yaml = cs(CONFIG);
        assert_eq!(
            lmflow_graph_init_from_yaml(g, yaml.as_ptr()),
            0,
            "init failed: {}",
            last_error()
        );

        let port_out = cs("out");
        let poller = lmflow_graph_add_poller(g, port_out.as_ptr());
        assert!(!poller.is_null(), "add_poller failed: {}", last_error());

        assert_eq!(lmflow_graph_start(g), 0, "start failed: {}", last_error());
        assert_eq!(lmflow_graph_state(g), 2, "should be Running(2) after start");

        let port_in = cs("in");
        let input = lmflow_graph_input(g, port_in.as_ptr());
        assert!(!input.is_null(), "graph_input failed: {}", last_error());

        for i in 0..5i32 {
            assert_eq!(
                lmflow_input_send(input, make_int_packet(i, i as i64)),
                0,
                "send failed: {}",
                last_error()
            );
            let mut out = LMFlowPacket {
                payload: std::ptr::null_mut(),
                type_id: 0,
                timestamp: 0,
                owner: std::ptr::null_mut(),
                drop_fn: None,
            };
            assert_eq!(
                lmflow_poller_next_status(poller, &mut out),
                0,
                "packet #{i} should be retrievable"
            );
            assert!(!out.payload.is_null());
            assert_eq!(
                *(out.payload as *const i32),
                i,
                "value should pass through the pipeline unchanged"
            );
            assert_eq!(out.timestamp, i as i64);
            // 语义 3:poller 移交所有权,调用方必须释放
            lmflow_packet_drop(&mut out);
            assert!(out.payload.is_null(), "fields should be zeroed after drop");
            lmflow_packet_drop(&mut out); // 重复调用必须安全
        }

        lmflow_graph_close_all_inputs(g);
        assert_eq!(
            lmflow_graph_wait_done(g),
            0,
            "wait_done failed: {}",
            last_error()
        );
        assert_eq!(
            lmflow_graph_state(g),
            4,
            "should be Terminated(4) after finishing"
        );

        lmflow_input_free(input);
        lmflow_poller_free(poller);
        lmflow_graph_free(g);
    }
}

#[test]
fn c_abi_can_pump_a_delegating_executor() {
    common::register_test_kernels();
    unsafe {
        let graph = lmflow_graph_new();
        let yaml = cs(r#"
executors:
  - { name: host, type: DelegatingExecutor }
nodes:
  - { name: pass, kernel: PassThrough, executor: host, input_ports: [in], output_ports: [out] }
input_ports: [in]
output_ports: [out]
"#);
        assert_eq!(lmflow_graph_init_from_yaml(graph, yaml.as_ptr()), 0);
        let output = cs("out");
        let poller = lmflow_graph_add_poller(graph, output.as_ptr());
        assert!(!poller.is_null());
        assert_eq!(lmflow_graph_start(graph), 0);
        let input_name = cs("in");
        let input = lmflow_graph_input(graph, input_name.as_ptr());
        assert_eq!(lmflow_input_send(input, make_int_packet(7, 0)), 0);

        let mut packet = LMFlowPacket::default();
        assert_eq!(lmflow_poller_try_next_status(poller, &mut packet), 5);
        assert!(lmflow_graph_pump_step(graph));
        assert_eq!(lmflow_poller_try_next_status(poller, &mut packet), 0);
        assert_eq!(*(packet.payload as *const i32), 7);
        lmflow_packet_drop(&mut packet);

        lmflow_graph_close_all_inputs(graph);
        assert_eq!(lmflow_graph_wait_done(graph), 0);
        lmflow_input_free(input);
        lmflow_poller_free(poller);
        lmflow_graph_free(graph);
    }
}

#[test]
fn c_abi_wakeup_callback_coalesces_delegated_tasks() {
    use std::sync::atomic::{AtomicUsize, Ordering};
    static WAKES: AtomicUsize = AtomicUsize::new(0);
    unsafe extern "C" fn wake(_user: *mut c_void) {
        WAKES.fetch_add(1, Ordering::SeqCst);
    }

    common::register_test_kernels();
    WAKES.store(0, Ordering::SeqCst);
    unsafe {
        let graph = lmflow_graph_new();
        let yaml = cs(r#"
executors:
  - { name: host, type: DelegatingExecutor }
nodes:
  - { name: pass, kernel: PassThrough, executor: host, input_ports: [in], output_ports: [out] }
input_ports: [in]
output_ports: [out]
"#);
        assert_eq!(lmflow_graph_init_from_yaml(graph, yaml.as_ptr()), 0);
        assert_eq!(
            lmflow_graph_set_wakeup_callback(graph, Some(wake), std::ptr::null_mut()),
            0
        );
        assert_eq!(lmflow_graph_start(graph), 0);
        let input_name = cs("in");
        let input = lmflow_graph_input(graph, input_name.as_ptr());
        assert_eq!(lmflow_input_send(input, make_int_packet(1, 0)), 0);
        assert_eq!(lmflow_input_send(input, make_int_packet(2, 1)), 0);
        assert_eq!(
            WAKES.load(Ordering::SeqCst),
            1,
            "multiple queued delegated tasks should share one wakeup"
        );
        while lmflow_graph_pump_step(graph) {}
        assert_eq!(lmflow_input_send(input, make_int_packet(3, 2)), 0);
        assert_eq!(
            WAKES.load(Ordering::SeqCst),
            2,
            "draining to false should re-arm the next wakeup"
        );
        lmflow_graph_set_wakeup_callback(graph, None, std::ptr::null_mut());
        lmflow_graph_cancel(graph);
        let _ = lmflow_graph_wait_done(graph);
        lmflow_input_free(input);
        lmflow_graph_free(graph);
    }
}

#[test]
fn builtin_packet_types_roundtrip() {
    unsafe {
        // 整数
        let mut p = lmflow_packet_from_i64(-7, 3);
        assert_eq!(p.type_id, 2, "LMFLOW_TYPE_I64");
        let mut v = 0i64;
        assert!(lmflow_packet_as_i64(&p, &mut v));
        assert_eq!(v, -7);
        assert_eq!(p.timestamp, 3);
        // 类型不符必须返回 false 而不是乱读内存
        let mut d = 0f64;
        assert!(
            !lmflow_packet_as_f64(&p, &mut d),
            "an I64 packet should not be read as F64"
        );
        lmflow_packet_drop(&mut p);

        // 浮点 / 布尔
        let mut p = lmflow_packet_from_f64(1.5, 0);
        assert!(lmflow_packet_as_f64(&p, &mut d) && d == 1.5);
        lmflow_packet_drop(&mut p);
        let mut b = false;
        let mut p = lmflow_packet_from_bool(true, 0);
        assert!(lmflow_packet_as_bool(&p, &mut b) && b);
        lmflow_packet_drop(&mut p);

        // 字符串
        let s = cs("你好");
        let mut p = lmflow_packet_from_str(s.as_ptr(), 0);
        let mut out: *const c_char = std::ptr::null();
        assert!(lmflow_packet_as_str(&p, &mut out));
        assert_eq!(CStr::from_ptr(out).to_str().unwrap(), "你好");
        lmflow_packet_drop(&mut p);

        // 字节块(引擎内部拷贝一份,源可立即失效)
        let data = [1u8, 2, 3, 4];
        let mut p = lmflow_packet_from_bytes(data.as_ptr() as *const c_void, 4, 0);
        let mut ptr: *const c_void = std::ptr::null();
        let mut len = 0usize;
        assert!(lmflow_packet_as_bytes(&p, &mut ptr, &mut len));
        assert_eq!(len, 4);
        assert_eq!(std::slice::from_raw_parts(ptr as *const u8, 4), &data);
        lmflow_packet_drop(&mut p);
    }
}

#[test]
fn buffer_alloc_view_and_cow() {
    unsafe {
        let shape = [2i64, 3, 4];
        let mut buf = LMFlowBuffer::default();
        let mut p = lmflow_packet_new_buffer(3, shape.as_ptr(), 7 /*F32*/, 0, &mut buf);
        assert!(!p.payload.is_null(), "allocation failed: {}", last_error());
        assert_eq!(p.type_id, 6, "LMFLOW_TYPE_BUFFER");
        assert_eq!(buf.ndim, 3);
        assert_eq!(&buf.shape[..3], &[2, 3, 4]);
        // 行优先连续:最后一维步长 = 元素大小
        assert_eq!(&buf.strides[..3], &[3 * 4 * 4, 4 * 4, 4]);
        assert!(!buf.data.is_null());

        // 引擎分配的缓冲可就地写入
        *(buf.data as *mut f32) = 1.25;

        // 只读视图
        let mut view = LMFlowBuffer::default();
        assert!(lmflow_packet_as_buffer(&p, &mut view));
        assert_eq!(*(view.data as *const f32), 1.25);
        assert_eq!(
            view.flags & 1,
            1,
            "the view from as_buffer should be marked READONLY"
        );

        // CoW:独占时零拷贝(指针不变)
        let before = buf.data;
        let mut m = LMFlowBuffer::default();
        assert_eq!(lmflow_packet_make_mutable_buffer(&mut p, &mut m), 0);
        assert_eq!(m.data, before, "CoW should not copy when exclusive");

        lmflow_packet_drop(&mut p);
    }
}

#[test]
fn buffer_storage_is_aligned_for_every_dtype() {
    for dtype in 0..=8 {
        let alignment = lmflow_dtype_align(dtype);
        assert!(alignment > 0, "dtype {} has no alignment", dtype);

        let mut owned = lmflow::BufferData::new(&[2, 3], dtype).unwrap();
        assert_eq!(owned.bytes.as_ptr() as usize % alignment, 0);
        owned.bytes.fill(0x5a);
        let cloned = owned.clone();
        assert_eq!(cloned.bytes.as_ptr() as usize % alignment, 0);
        assert_eq!(&cloned.bytes[..], &owned.bytes[..]);

        unsafe {
            let shape = [2i64, 3];
            let mut view = LMFlowBuffer::default();
            let mut packet = lmflow_packet_new_buffer(2, shape.as_ptr(), dtype, 0, &mut view);
            assert!(!packet.payload.is_null(), "{}", last_error());
            assert_eq!(view.data as usize % alignment, 0);

            let mut shared = lmflow_packet_clone(&packet);
            let mut mutable_view = LMFlowBuffer::default();
            assert_eq!(
                lmflow_packet_make_mutable_buffer(&mut shared, &mut mutable_view),
                0
            );
            assert_ne!(mutable_view.data, view.data, "CoW must copy when shared");
            assert_eq!(mutable_view.data as usize % alignment, 0);

            lmflow_packet_drop(&mut shared);
            lmflow_packet_drop(&mut packet);
        }
    }
    assert_eq!(lmflow_dtype_align(-1), 0);
}

#[test]
fn adopt_rejects_misaligned_data_without_releasing_owner() {
    unsafe {
        let values = [1.25f64, 2.5];
        let mut bytes = vec![0u8; 32];
        let data = bytes.as_mut_ptr().add(1);
        std::ptr::copy_nonoverlapping(values.as_ptr() as *const u8, data, 16);
        let releases = Arc::new(AtomicUsize::new(0));
        let owner = Box::new(AdoptedBufferOwner {
            bytes,
            releases: releases.clone(),
        });
        let user_data = Box::into_raw(owner) as *mut c_void;
        let source = LMFlowBuffer {
            data: data as *mut c_void,
            shape: [2, 0, 0, 0, 0, 0, 0, 0],
            strides: [8, 0, 0, 0, 0, 0, 0, 0],
            ndim: 1,
            dtype: 8, /* F64 */
            flags: 0,
            ..Default::default()
        };

        let packet =
            lmflow_packet_adopt_buffer(&source, 0, Some(release_adopted_buffer), user_data);
        assert!(packet.payload.is_null(), "misaligned adopt must fail");
        assert!(last_error().contains("data pointer is not aligned"));
        assert_eq!(releases.load(Ordering::SeqCst), 0);

        // from_buffer 的逐字节拷贝路径必须接受同一块未对齐内存,并返回对齐副本。
        let mut copied = lmflow_packet_from_buffer(&source, 0);
        assert!(!copied.payload.is_null(), "{}", last_error());
        let mut view = LMFlowBuffer::default();
        assert!(lmflow_packet_as_buffer(&copied, &mut view));
        assert_eq!(view.data as usize % std::mem::align_of::<f64>(), 0);
        assert_eq!(
            std::slice::from_raw_parts(view.data as *const f64, 2),
            &values
        );
        lmflow_packet_drop(&mut copied);

        // adopt 失败不转移所有权,调用方仍负责释放 owner。
        drop(Box::from_raw(user_data as *mut AdoptedBufferOwner));
    }
}

#[test]
fn adopt_rejects_misaligned_active_stride_without_releasing_owner() {
    unsafe {
        let releases = Arc::new(AtomicUsize::new(0));
        let mut owner = Box::new(AdoptedBufferOwner {
            bytes: vec![0u8; 32],
            releases: releases.clone(),
        });
        let data = owner.bytes.as_mut_ptr() as *mut c_void;
        let user_data = Box::into_raw(owner) as *mut c_void;
        let source = LMFlowBuffer {
            data,
            shape: [1, 2, 0, 0, 0, 0, 0, 0],
            strides: [0, 9, 0, 0, 0, 0, 0, 0],
            ndim: 2,
            dtype: 8, /* F64 */
            flags: 0,
            ..Default::default()
        };

        let packet =
            lmflow_packet_adopt_buffer(&source, 0, Some(release_adopted_buffer), user_data);
        assert!(
            packet.payload.is_null(),
            "misaligned stride adopt must fail"
        );
        assert!(last_error().contains("stride[1] 9 is not a multiple"));
        assert_eq!(releases.load(Ordering::SeqCst), 0);
        drop(Box::from_raw(user_data as *mut AdoptedBufferOwner));
    }
}

#[test]
fn uninitialized_buffer_preserves_caller_writes() {
    unsafe {
        let shape = [2i64, 3];
        let mut buffer = LMFlowBuffer::default();
        let mut packet =
            lmflow_packet_new_buffer_uninit(2, shape.as_ptr(), 0 /*U8*/, 9, &mut buffer);
        assert!(
            !packet.owner.is_null(),
            "allocation failed: {}",
            last_error()
        );
        assert_eq!(&buffer.shape[..2], &shape);
        assert_eq!(&buffer.strides[..2], &[3, 1]);

        let output = std::slice::from_raw_parts_mut(buffer.data as *mut u8, 6);
        output.copy_from_slice(&[1, 2, 3, 4, 5, 6]);

        let mut view = LMFlowBuffer::default();
        assert!(lmflow_packet_as_buffer(&packet, &mut view));
        assert_eq!(
            std::slice::from_raw_parts(view.data as *const u8, 6),
            &[1, 2, 3, 4, 5, 6]
        );
        assert_eq!(packet.timestamp, 9);
        lmflow_packet_drop(&mut packet);
    }
}

#[test]
fn graph_buffer_pool_reuses_storage_and_new_buffer_zeroes_it() {
    register_test_kernels();
    BUFFER_POOL_PROBE.store(0, Ordering::SeqCst);
    unsafe {
        let graph = lmflow_graph_new();
        let yaml = cs(r#"
buffer_pool_max_bytes: 4096
nodes:
  - { name: probe, kernel: CAbiBufferPoolProbe, input_ports: [in] }
input_ports: [in]
"#);
        assert_eq!(lmflow_graph_init_from_yaml(graph, yaml.as_ptr()), 0);
        assert_eq!(lmflow_graph_start(graph), 0);
        let input = lmflow_graph_input(graph, c"in".as_ptr());
        assert_eq!(lmflow_input_send(input, lmflow_packet_from_i64(1, 0)), 0);
        assert_eq!(lmflow_graph_wait_until_idle(graph), 0);
        assert_eq!(
            BUFFER_POOL_PROBE.load(Ordering::SeqCst),
            3,
            "pool probe failed: {}",
            last_error()
        );
        lmflow_graph_close_all_inputs(graph);
        assert_eq!(lmflow_graph_wait_done(graph), 0);
        lmflow_input_free(input);
        lmflow_graph_free(graph);
    }
}

#[test]
fn cow_copies_when_shared() {
    unsafe {
        let shape = [4i64];
        let mut b = LMFlowBuffer::default();
        let mut p1 = lmflow_packet_new_buffer(1, shape.as_ptr(), 0 /*U8*/, 0, &mut b);
        *(b.data as *mut u8) = 0x11;

        // 显式再持一份引用 → 共享
        let mut p2 = lmflow_packet_clone(&p1);
        assert!(!p2.owner.is_null());
        assert_eq!(
            p2.payload, p1.payload,
            "clone only bumps the refcount, does not copy data"
        );

        // 此时 make_mutable 必须复制,且不污染另一份
        let mut m = LMFlowBuffer::default();
        assert_eq!(lmflow_packet_make_mutable_buffer(&mut p2, &mut m), 0);
        assert_ne!(m.data, b.data, "CoW must copy when shared");
        *(m.data as *mut u8) = 0x22;
        assert_eq!(
            *(b.data as *const u8),
            0x11,
            "the original branch must not be polluted"
        );

        lmflow_packet_drop(&mut p1);
        lmflow_packet_drop(&mut p2);
    }
}

#[test]
fn adopt_buffer_is_zero_copy_and_releases_after_last_clone() {
    unsafe {
        let (source, user_data, releases) = adopted_u8_buffer(
            vec![1, 2, 3, 4],
            [4, 0, 0, 0, 0, 0, 0, 0],
            [1, 0, 0, 0, 0, 0, 0, 0],
            1,
            false,
        );
        let mut packet =
            lmflow_packet_adopt_buffer(&source, 7, Some(release_adopted_buffer), user_data);
        assert!(!packet.payload.is_null(), "{}", last_error());
        assert_eq!(packet.payload, source.data, "adoption must not copy");
        assert_eq!(packet.type_id, type_id::BUFFER);
        assert_eq!(packet.timestamp, 7);

        let mut view = LMFlowBuffer::default();
        assert!(lmflow_packet_as_buffer(&packet, &mut view));
        assert_eq!(view.data, source.data);
        assert_eq!(&view.shape[..1], &[4]);
        assert_eq!(view.flags, 1, "all borrowed views are read-only");

        let mut clone = lmflow_packet_clone(&packet);
        assert_eq!(clone.payload, source.data);
        lmflow_packet_drop(&mut packet);
        assert_eq!(
            releases.load(Ordering::SeqCst),
            0,
            "the first drop must keep shared external memory alive"
        );
        lmflow_packet_drop(&mut clone);
        assert_eq!(
            releases.load(Ordering::SeqCst),
            1,
            "the external owner must be released exactly once"
        );
    }
}

#[test]
fn packet_clone_is_safe_when_shared_across_threads() {
    unsafe {
        let mut original = lmflow_packet_from_i64(42, 7);
        const THREADS: usize = 16;
        const CLONES_PER_THREAD: usize = 128;
        let source = SendPacket(original);
        let barrier = std::sync::Barrier::new(THREADS);

        std::thread::scope(|scope| {
            for _ in 0..THREADS {
                let source = &source;
                let barrier = &barrier;
                scope.spawn(move || {
                    barrier.wait();
                    let mut clones = Vec::with_capacity(CLONES_PER_THREAD);
                    for _ in 0..CLONES_PER_THREAD {
                        let clone = lmflow_packet_clone(&source.0);
                        assert!(!clone.owner.is_null(), "{}", last_error());
                        clones.push(clone);
                    }
                    for mut clone in clones {
                        let mut value = 0i64;
                        assert!(lmflow_packet_as_i64(&clone, &mut value));
                        assert_eq!(value, 42);
                        lmflow_packet_drop(&mut clone);
                    }
                });
            }
        });

        let mut value = 0i64;
        assert!(lmflow_packet_as_i64(&original, &mut value));
        assert_eq!(value, 42);
        lmflow_packet_drop(&mut original);
        assert!(original.owner.is_null());
    }
}

#[test]
fn adopted_buffer_final_release_may_run_on_another_thread() {
    unsafe {
        let (source, user_data, releases) = adopted_u8_buffer(
            vec![1, 2, 3, 4],
            [4, 0, 0, 0, 0, 0, 0, 0],
            [1, 0, 0, 0, 0, 0, 0, 0],
            1,
            false,
        );
        let mut original =
            lmflow_packet_adopt_buffer(&source, 0, Some(release_adopted_buffer), user_data);
        let clone = SendPacket(lmflow_packet_clone(&original));
        lmflow_packet_drop(&mut original);
        let releases_in_thread = releases.clone();
        std::thread::spawn(move || {
            clone.drop_packet();
            assert_eq!(releases_in_thread.load(Ordering::SeqCst), 1);
        })
        .join()
        .unwrap();
        assert_eq!(releases.load(Ordering::SeqCst), 1);
    }
}

#[test]
fn adopted_empty_buffer_is_still_a_typed_packet() {
    unsafe {
        let (source, user_data, releases) = adopted_u8_buffer(
            Vec::new(),
            [0, 0, 0, 0, 0, 0, 0, 0],
            [1, 0, 0, 0, 0, 0, 0, 0],
            1,
            false,
        );
        let mut packet =
            lmflow_packet_adopt_buffer(&source, 0, Some(release_adopted_buffer), user_data);
        assert!(
            !packet.payload.is_null(),
            "a zero-element buffer must not be confused with an empty packet"
        );
        assert_eq!(packet.type_id, type_id::BUFFER);
        let mut view = LMFlowBuffer::default();
        assert!(lmflow_packet_as_buffer(&packet, &mut view));
        assert_eq!(view.shape[0], 0);
        assert_eq!(view.data, source.data);
        lmflow_packet_drop(&mut packet);
        assert_eq!(releases.load(Ordering::SeqCst), 1);
    }
}

#[test]
fn writable_adopted_buffer_mutates_in_place_when_exclusive() {
    unsafe {
        let (source, user_data, releases) = adopted_u8_buffer(
            vec![10, 20, 30, 40],
            [2, 2, 0, 0, 0, 0, 0, 0],
            [2, 1, 0, 0, 0, 0, 0, 0],
            2,
            false,
        );
        let mut packet =
            lmflow_packet_adopt_buffer(&source, 0, Some(release_adopted_buffer), user_data);
        let mut writable = LMFlowBuffer::default();
        assert_eq!(
            lmflow_packet_make_mutable_buffer(&mut packet, &mut writable),
            0,
            "{}",
            last_error()
        );
        assert_eq!(writable.data, source.data);
        assert_eq!(&writable.strides[..2], &[2, 1]);
        assert_eq!(writable.flags, 0);
        *(writable.data as *mut u8).add(1) = 99;

        let mut view = LMFlowBuffer::default();
        assert!(lmflow_packet_as_buffer(&packet, &mut view));
        assert_eq!(
            std::slice::from_raw_parts(view.data as *const u8, 4),
            &[10, 99, 30, 40]
        );
        lmflow_packet_drop(&mut packet);
        assert_eq!(releases.load(Ordering::SeqCst), 1);
    }
}

#[test]
fn readonly_and_shared_adopted_buffers_copy_on_write() {
    unsafe {
        let (readonly, readonly_owner, readonly_releases) = adopted_u8_buffer(
            vec![5, 6, 7, 8],
            [4, 0, 0, 0, 0, 0, 0, 0],
            [1, 0, 0, 0, 0, 0, 0, 0],
            1,
            true,
        );
        let mut packet =
            lmflow_packet_adopt_buffer(&readonly, 0, Some(release_adopted_buffer), readonly_owner);
        let mut writable = LMFlowBuffer::default();
        assert_eq!(
            lmflow_packet_make_mutable_buffer(&mut packet, &mut writable),
            0
        );
        assert_ne!(writable.data, readonly.data);
        assert_eq!(
            readonly_releases.load(Ordering::SeqCst),
            1,
            "copying a read-only adopted view releases its external owner"
        );
        *(writable.data as *mut u8) = 42;
        lmflow_packet_drop(&mut packet);
        assert_eq!(readonly_releases.load(Ordering::SeqCst), 1);

        let (shared, shared_owner, shared_releases) = adopted_u8_buffer(
            vec![11, 12, 13, 14],
            [4, 0, 0, 0, 0, 0, 0, 0],
            [1, 0, 0, 0, 0, 0, 0, 0],
            1,
            false,
        );
        let mut original =
            lmflow_packet_adopt_buffer(&shared, 0, Some(release_adopted_buffer), shared_owner);
        let mut branch = lmflow_packet_clone(&original);
        let mut branch_view = LMFlowBuffer::default();
        assert_eq!(
            lmflow_packet_make_mutable_buffer(&mut branch, &mut branch_view),
            0
        );
        assert_ne!(branch_view.data, shared.data);
        assert_eq!(shared_releases.load(Ordering::SeqCst), 0);
        *(branch_view.data as *mut u8) = 77;
        assert_eq!(*(shared.data as *const u8), 11);
        lmflow_packet_drop(&mut branch);
        assert_eq!(shared_releases.load(Ordering::SeqCst), 0);
        lmflow_packet_drop(&mut original);
        assert_eq!(shared_releases.load(Ordering::SeqCst), 1);
    }
}

#[test]
fn adopt_buffer_preserves_non_contiguous_and_negative_strides() {
    unsafe {
        let (transposed, owner, releases) = adopted_u8_buffer(
            vec![0, 1, 2, 3, 4, 5],
            [3, 2, 0, 0, 0, 0, 0, 0],
            [1, 3, 0, 0, 0, 0, 0, 0],
            2,
            false,
        );
        let mut packet =
            lmflow_packet_adopt_buffer(&transposed, 0, Some(release_adopted_buffer), owner);
        let mut view = LMFlowBuffer::default();
        assert!(lmflow_packet_as_buffer(&packet, &mut view));
        assert_eq!(view.data, transposed.data);
        assert_eq!(&view.strides[..2], &[1, 3]);
        lmflow_packet_drop(&mut packet);
        assert_eq!(releases.load(Ordering::SeqCst), 1);

        let (mut reversed, owner, releases) = adopted_u8_buffer(
            vec![10, 20, 30, 40],
            [4, 0, 0, 0, 0, 0, 0, 0],
            [-1, 0, 0, 0, 0, 0, 0, 0],
            1,
            true,
        );
        reversed.data = (reversed.data as *mut u8).add(3) as *mut c_void;
        let mut packet =
            lmflow_packet_adopt_buffer(&reversed, 0, Some(release_adopted_buffer), owner);
        let mut writable = LMFlowBuffer::default();
        assert_eq!(
            lmflow_packet_make_mutable_buffer(&mut packet, &mut writable),
            0
        );
        assert_eq!(&writable.strides[..1], &[1]);
        assert_eq!(
            std::slice::from_raw_parts(writable.data as *const u8, 4),
            &[40, 30, 20, 10]
        );
        assert_eq!(releases.load(Ordering::SeqCst), 1);
        lmflow_packet_drop(&mut packet);
    }
}

#[test]
fn adopt_buffer_failure_does_not_take_ownership() {
    unsafe {
        let (mut source, user_data, releases) = adopted_u8_buffer(
            vec![1, 2],
            [2, 0, 0, 0, 0, 0, 0, 0],
            [1, 0, 0, 0, 0, 0, 0, 0],
            1,
            false,
        );
        source.device = 1;
        let packet =
            lmflow_packet_adopt_buffer(&source, 0, Some(release_adopted_buffer), user_data);
        assert!(packet.payload.is_null());
        assert!(last_error().contains("device"));
        assert_eq!(
            releases.load(Ordering::SeqCst),
            0,
            "failed adoption must leave ownership with the caller"
        );
        release_adopted_buffer(user_data);
        assert_eq!(releases.load(Ordering::SeqCst), 1);

        let packet = lmflow_packet_adopt_buffer(&source, 0, None, std::ptr::null_mut());
        assert!(packet.payload.is_null());
        assert!(last_error().contains("release_fn"));
    }
}

#[test]
fn from_buffer_handles_non_contiguous_strides() {
    unsafe {
        // 源:行优先连续的 2x3 i32 = [[0,1,2],[3,4,5]]
        let data: [i32; 6] = [0, 1, 2, 3, 4, 5];
        let esz = 4i64;
        // 按「转置视图」3x2 来描述它:shape=[3,2],strides=[esz, 3*esz](非连续)
        let mut shape = [0i64; 8];
        shape[0] = 3;
        shape[1] = 2;
        let mut strides = [0i64; 8];
        strides[0] = esz;
        strides[1] = 3 * esz;
        let src = LMFlowBuffer {
            data: data.as_ptr() as *mut c_void,
            ndim: 2,
            shape,
            strides,
            dtype: 4, // I32
            ..Default::default()
        };

        let mut p = lmflow_packet_from_buffer(&src, 0);
        assert!(!p.payload.is_null(), "{}", last_error());

        // 取回:应被展平成行优先连续的 3x2 = [[0,3],[1,4],[2,5]]
        let mut view = LMFlowBuffer::default();
        assert!(lmflow_packet_as_buffer(&p, &mut view));
        assert_eq!(&view.shape[..2], &[3, 2]);
        let out = std::slice::from_raw_parts(view.data as *const i32, 6);
        assert_eq!(
            out,
            &[0, 3, 1, 4, 2, 5],
            "transposed (non-contiguous) strides must be flattened element-by-element correctly, not mis-copied row by row"
        );
        lmflow_packet_drop(&mut p);
    }
}

/// 整块连续的 HWC 缓冲必须走一次性整块拷贝,而不是按「最后一维 = 一行」逐行搬。
///
/// 通用路径以最后一维为一行,而 HWC 图像的最后一维是通道数(2/3/4)—— 那会退化成
/// 几百万次几字节的拷贝(实测 1920x1080x2 要 6.7ms,约 600MB/s)。本测试同时钉住
/// **正确性**(内容逐字节相同)与**不变量**(连续布局下 strides 恰为紧密行优先),
/// 后者正是快路径的判据;判据写错就会静默走回慢路或拷错。
#[test]
fn from_buffer_copies_contiguous_hwc_in_one_shot() {
    unsafe {
        // 32x16x3 u8 的 HWC 图:最后一维 3,正是会触发退化的形状
        const H: usize = 32;
        const W: usize = 16;
        const C: usize = 3;
        let data: Vec<u8> = (0..(H * W * C)).map(|i| (i % 251) as u8).collect();
        let mut shape = [0i64; 8];
        shape[0] = H as i64;
        shape[1] = W as i64;
        shape[2] = C as i64;
        let mut strides = [0i64; 8];
        strides[0] = (W * C) as i64; // 紧密行优先
        strides[1] = C as i64;
        strides[2] = 1;
        let src = LMFlowBuffer {
            data: data.as_ptr() as *mut c_void,
            ndim: 3,
            shape,
            strides,
            dtype: 0, // U8
            ..Default::default()
        };

        let mut p = lmflow_packet_from_buffer(&src, 0);
        assert!(!p.payload.is_null(), "{}", last_error());

        let mut view = LMFlowBuffer::default();
        assert!(lmflow_packet_as_buffer(&p, &mut view));
        assert_eq!(&view.shape[..3], &[H as i64, W as i64, C as i64]);
        let out = std::slice::from_raw_parts(view.data as *const u8, H * W * C);
        assert_eq!(
            out,
            &data[..],
            "a contiguous HWC buffer must be copied byte-for-byte"
        );
        // 取回的视图必须仍是紧密行优先 —— 这是快路径判据成立的前提。
        assert_eq!(
            &view.strides[..3],
            &[(W * C) as i64, C as i64, 1],
            "engine-side buffers are packed row-major; the fast path keys off exactly this"
        );
        lmflow_packet_drop(&mut p);
    }
}

/// 负步长(numpy 的 `arr[::-1]`)必须逐元素拷对 —— 它绝不能被误判成连续而整块拷。
#[test]
fn from_buffer_handles_negative_stride() {
    unsafe {
        // 源:连续的 4 个 i32 = [10,20,30,40];按「反向视图」描述它
        let data: [i32; 4] = [10, 20, 30, 40];
        let esz = 4i64;
        let mut shape = [0i64; 8];
        shape[0] = 4;
        let mut strides = [0i64; 8];
        strides[0] = -esz;
        let src = LMFlowBuffer {
            // 反向视图的 data 指向最后一个元素
            data: data.as_ptr().add(3) as *mut c_void,
            ndim: 1,
            shape,
            strides,
            dtype: 4, // I32
            ..Default::default()
        };

        let mut p = lmflow_packet_from_buffer(&src, 0);
        assert!(!p.payload.is_null(), "{}", last_error());
        let mut view = LMFlowBuffer::default();
        assert!(lmflow_packet_as_buffer(&p, &mut view));
        let out = std::slice::from_raw_parts(view.data as *const i32, 4);
        assert_eq!(
            out,
            &[40, 30, 20, 10],
            "a negative stride must be flattened in reverse, never taken for a contiguous block"
        );
        lmflow_packet_drop(&mut p);
    }
}

#[test]
fn from_buffer_rejects_invalid_descriptors_before_dereferencing() {
    unsafe {
        let data = [1u8, 2];
        let valid = LMFlowBuffer {
            data: data.as_ptr() as *mut c_void,
            shape: [2, 0, 0, 0, 0, 0, 0, 0],
            strides: [1, 0, 0, 0, 0, 0, 0, 0],
            ndim: 1,
            dtype: 0,
            ..Default::default()
        };

        let rejected = |buffer: &LMFlowBuffer, expected: &str| {
            let packet = lmflow_packet_from_buffer(buffer, 0);
            assert!(
                packet.payload.is_null(),
                "invalid descriptor unexpectedly produced a packet"
            );
            let message = last_error();
            assert!(message.contains(expected), "{message}");
        };

        let mut buffer = valid;
        buffer.ndim = 0;
        rejected(&buffer, "ndim");

        let mut buffer = valid;
        buffer.ndim = 9;
        rejected(&buffer, "ndim");

        let mut buffer = valid;
        buffer.dtype = 99;
        rejected(&buffer, "dtype");

        let mut buffer = valid;
        buffer.shape[0] = -1;
        rejected(&buffer, "must not be negative");

        let mut buffer = valid;
        buffer.device = 1;
        buffer.data = std::ptr::dangling_mut::<c_void>();
        rejected(&buffer, "only LMFLOW_DEVICE_CPU");

        let mut buffer = valid;
        buffer.flags = 2;
        rejected(&buffer, "unknown bits");

        let mut buffer = valid;
        buffer.reserved[0] = 1;
        rejected(&buffer, "reserved fields must be zero");

        let mut buffer = valid;
        buffer.shape[1] = 1;
        rejected(&buffer, "shape entries after ndim");

        let mut buffer = valid;
        buffer.strides[1] = 1;
        rejected(&buffer, "stride entries after ndim");

        let mut buffer = valid;
        buffer.data = std::ptr::null_mut();
        rejected(&buffer, "data must be non-null");

        let mut buffer = valid;
        buffer.data = std::ptr::dangling_mut::<c_void>();
        buffer.shape[0] = 3;
        buffer.strides[0] = i64::MAX;
        rejected(&buffer, "exceeds platform pointer offsets");

        let mut buffer = valid;
        buffer.data = std::ptr::dangling_mut::<c_void>();
        buffer.shape[0] = 3;
        buffer.strides[0] = i64::MIN;
        rejected(&buffer, "exceeds platform pointer offsets");

        let mut readonly = valid;
        readonly.flags = 1;
        let mut packet = lmflow_packet_from_buffer(&readonly, 0);
        assert!(!packet.payload.is_null(), "{}", last_error());
        lmflow_packet_drop(&mut packet);

        let broadcast_source = [9u8];
        let broadcast = LMFlowBuffer {
            data: broadcast_source.as_ptr() as *mut c_void,
            shape: [3, 0, 0, 0, 0, 0, 0, 0],
            strides: [0, 0, 0, 0, 0, 0, 0, 0],
            ndim: 1,
            dtype: 0,
            ..Default::default()
        };
        let mut packet = lmflow_packet_from_buffer(&broadcast, 0);
        assert!(!packet.payload.is_null(), "{}", last_error());
        let mut view = LMFlowBuffer::default();
        assert!(lmflow_packet_as_buffer(&packet, &mut view));
        assert_eq!(
            std::slice::from_raw_parts(view.data as *const u8, 3),
            &[9, 9, 9],
            "zero strides are valid broadcast views"
        );
        lmflow_packet_drop(&mut packet);
    }
}

#[test]
fn adopted_buffer_releases_once_after_graph_fanout_and_cancel() {
    common::register_test_kernels();
    unsafe {
        let graph = lmflow_graph_new();
        let yaml = cs(r#"
nodes:
  - { name: left, kernel: PassThrough, input_ports: [in], output_ports: [left_out] }
  - { name: right, kernel: PassThrough, input_ports: [in], output_ports: [right_out] }
input_ports: [in]
output_ports: [left_out, right_out]
"#);
        assert_eq!(lmflow_graph_init_from_yaml(graph, yaml.as_ptr()), 0);
        let left = lmflow_graph_add_poller(graph, c"left_out".as_ptr());
        let right = lmflow_graph_add_poller(graph, c"right_out".as_ptr());
        assert!(!left.is_null() && !right.is_null(), "{}", last_error());
        assert_eq!(lmflow_graph_start(graph), 0);
        let input = lmflow_graph_input(graph, c"in".as_ptr());

        let (source, user_data, releases) = adopted_u8_buffer(
            vec![1, 2, 3, 4],
            [4, 0, 0, 0, 0, 0, 0, 0],
            [1, 0, 0, 0, 0, 0, 0, 0],
            1,
            false,
        );
        let packet =
            lmflow_packet_adopt_buffer(&source, 1, Some(release_adopted_buffer), user_data);
        assert_eq!(lmflow_input_send(input, packet), 0, "{}", last_error());
        assert_eq!(lmflow_graph_wait_until_idle(graph), 0, "{}", last_error());
        assert_eq!(
            releases.load(Ordering::SeqCst),
            0,
            "graph outputs still retain both fanout references"
        );

        lmflow_graph_cancel(graph);
        lmflow_graph_free(graph);
        lmflow_input_free(input);
        assert_eq!(
            releases.load(Ordering::SeqCst),
            0,
            "poller queues retain the two fanout references after graph cancellation"
        );
        lmflow_poller_free(left);
        assert_eq!(
            releases.load(Ordering::SeqCst),
            0,
            "the second poller still retains the shared external buffer"
        );
        lmflow_poller_free(right);
        assert_eq!(
            releases.load(Ordering::SeqCst),
            1,
            "the last fanout consumer must release the external owner once"
        );
    }
}

#[test]
fn new_buffer_rejects_ndim_above_the_fixed_descriptor_limit() {
    unsafe {
        let shape = [1i64; 9];
        let packet = lmflow_packet_new_buffer(9, shape.as_ptr(), 0, 0, std::ptr::null_mut());
        assert!(packet.payload.is_null());
        let message = last_error();
        assert!(message.contains("1..=8"), "{message}");
    }
}

#[test]
fn new_buffer_rejects_byte_count_overflow_without_allocating() {
    unsafe {
        let shape = [i64::MAX];
        let packet = lmflow_packet_new_buffer(1, shape.as_ptr(), 8, 0, std::ptr::null_mut());
        assert!(packet.payload.is_null());
        let message = last_error();
        assert!(message.contains("overflow"), "{message}");
    }
}

#[test]
fn make_mutable_rejects_borrowed_packet() {
    unsafe {
        // owner==NULL 的自建包不属于引擎,不能 CoW
        let mut p = make_int_packet(1, 0);
        let mut m = LMFlowBuffer::default();
        assert_ne!(
            lmflow_packet_make_mutable_buffer(&mut p, &mut m),
            0,
            "a self-built packet should be rejected with a readable reason"
        );
        assert!(last_error().contains("owner"), "{}", last_error());
        lmflow_packet_drop(&mut p);
    }
}

#[test]
fn null_pointers_do_not_crash() {
    unsafe {
        // 所有导出函数都应对空指针返回错误/默认值,而不是崩溃
        assert!(lmflow_graph_init_from_yaml(std::ptr::null_mut(), std::ptr::null()) != 0);
        assert!(lmflow_graph_start(std::ptr::null_mut()) != 0);
        assert!(!lmflow_graph_pump_step(std::ptr::null_mut()));
        assert!(lmflow_graph_input(std::ptr::null_mut(), std::ptr::null()).is_null());
        assert!(lmflow_graph_add_poller(std::ptr::null_mut(), std::ptr::null()).is_null());
        assert_eq!(
            lmflow_poller_next_status(std::ptr::null_mut(), std::ptr::null_mut()),
            1
        );
        assert_eq!(lmflow_graph_num_nodes(std::ptr::null_mut()), 0);
        assert_eq!(lmflow_ctx_num_inputs(std::ptr::null()), 0);
        assert_eq!(lmflow_ctx_input_timestamp(std::ptr::null()), i64::MIN);
        assert!(!lmflow_packet_as_i64(
            std::ptr::null(),
            std::ptr::null_mut()
        ));
        lmflow_packet_drop(std::ptr::null_mut());
        lmflow_graph_free(std::ptr::null_mut());
        lmflow_graph_cancel(std::ptr::null_mut());
        lmflow_graph_close_all_inputs(std::ptr::null_mut());
        lmflow_input_free(std::ptr::null_mut());
        lmflow_poller_free(std::ptr::null_mut());
    }
}

/// 句柄由调用方拥有:即使先 free 了图,句柄仍安全 —— 之后再用只得到「图已结束」,
/// 绝不 use-after-free。这守卫的是 Python/C++ 宿主先销毁 graph、后用 input/poller 的场景。
#[test]
fn handles_stay_safe_after_graph_free() {
    common::register_test_kernels();
    unsafe {
        let g = lmflow_graph_new();
        let yaml = cs(CONFIG);
        assert_eq!(lmflow_graph_init_from_yaml(g, yaml.as_ptr()), 0);
        let port_out = cs("out");
        let poller = lmflow_graph_add_poller(g, port_out.as_ptr());
        assert_eq!(lmflow_graph_start(g), 0);
        let port_in = cs("in");
        let input = lmflow_graph_input(g, port_in.as_ptr());
        assert!(!input.is_null() && !poller.is_null());

        // 先把图 free 掉(cancel + wait_done + 释放图槽),句柄却仍在手上
        lmflow_graph_free(g);

        // 往已结束的图发送:必须安全地返回错误(而不是崩溃/挂死)
        let rc = lmflow_input_send(input, make_int_packet(1, 0));
        assert_ne!(
            rc, 0,
            "graph has finished, send should error rather than UAF"
        );

        // poller 取包也安全:图已结束,返回 false
        let mut out = LMFlowPacket {
            payload: std::ptr::null_mut(),
            type_id: 0,
            timestamp: 0,
            owner: std::ptr::null_mut(),
            drop_fn: None,
        };
        assert_eq!(
            lmflow_poller_next_status(poller, &mut out),
            lmflow::status::code::CANCELLED,
            "freeing an unfinished graph cancels its retained poller"
        );

        // 归还句柄(此刻才真正释放引擎)
        lmflow_input_free(input);
        lmflow_poller_free(poller);
    }
}

#[test]
fn errors_are_reported_with_readable_text() {
    unsafe {
        let g = lmflow_graph_new();
        // 未 init 就 start
        assert_ne!(lmflow_graph_start(g), 0);
        assert!(last_error().contains("initialized"), "{}", last_error());

        // 坏 YAML
        let bad = cs("nodes: [ { kernel: X, typo: 1 } ]");
        assert_ne!(lmflow_graph_init_from_yaml(g, bad.as_ptr()), 0);
        assert!(!last_error().is_empty(), "must give a readable reason");

        lmflow_graph_free(g);
    }
}

#[test]
fn config_diagnostics_survive_the_c_abi() {
    register_test_kernels();
    unsafe {
        let g = lmflow_graph_new();
        let yaml = cs(
            "nodes:\n  - { name: sink, kernel: Sink, input_ports: [metdata] }\n\
             input_ports: [metadata]\n",
        );
        assert_ne!(lmflow_graph_init_from_yaml(g, yaml.as_ptr()), 0);
        let message = last_error();
        assert!(message.contains("nodes[0].input_ports[0]"), "{message}");
        assert!(message.contains("did you mean `metadata`"), "{message}");
        lmflow_graph_free(g);
    }
}

#[test]
fn unknown_subgraph_is_rejected_not_ignored() {
    unsafe {
        let g = lmflow_graph_new();
        // 引用不存在的子图 —— 必须报错,而不是静默忽略(子图现已支持,但名字要存在)
        let y = cs("nodes: [ { type: SomeSubgraph } ]");
        let rc = lmflow_graph_init_from_yaml(g, y.as_ptr());
        assert_ne!(
            rc, 0,
            "unknown subgraph must be rejected, not silently ignored"
        );
        assert!(last_error().contains("subgraph"), "{}", last_error());
        lmflow_graph_free(g);
    }
}

#[test]
fn to_dot_on_uninitialized_graph_is_valid_empty_digraph() {
    unsafe {
        let g = lmflow_graph_new();
        // 没 init 也不能崩:返回合法的空 digraph,可直接喂 graphviz
        let dot = CStr::from_ptr(lmflow_graph_to_dot_view(g, LMFLOW_DOT_TOPOLOGY))
            .to_string_lossy()
            .into_owned();
        assert!(dot.contains("digraph"), "{dot}");
        lmflow_graph_free(g);
    }
}

#[test]
fn introspection_through_c_abi() {
    common::register_test_kernels();
    unsafe {
        let g = lmflow_graph_new();
        let yaml = cs(CONFIG);
        assert_eq!(lmflow_graph_init_from_yaml(g, yaml.as_ptr()), 0);

        assert_eq!(lmflow_graph_num_nodes(g), 2);
        assert_eq!(lmflow_graph_num_input_ports(g), 1);
        assert_eq!(lmflow_graph_num_output_ports(g), 1);
        assert_eq!(
            CStr::from_ptr(lmflow_graph_node_name(g, 0))
                .to_str()
                .unwrap(),
            "n1"
        );
        assert_eq!(lmflow_graph_node_num_input_ports(g, 0), 1);
        assert_eq!(
            CStr::from_ptr(lmflow_graph_node_input_port_name(g, 0, 0))
                .to_str()
                .unwrap(),
            "in"
        );
        assert_eq!(
            CStr::from_ptr(lmflow_graph_input_port_name(g, 0))
                .to_str()
                .unwrap(),
            "in"
        );
        // 越界索引返回空串而不是崩溃
        assert_eq!(
            CStr::from_ptr(lmflow_graph_node_name(g, 99))
                .to_str()
                .unwrap(),
            ""
        );

        let dump = CStr::from_ptr(lmflow_graph_dump(g))
            .to_string_lossy()
            .into_owned();
        assert!(dump.contains("n1") && dump.contains("n2"), "{dump}");

        let dot = CStr::from_ptr(lmflow_graph_to_dot_view(g, LMFLOW_DOT_TOPOLOGY))
            .to_string_lossy()
            .into_owned();
        assert!(
            dot.contains("digraph lmflow") && dot.contains("n1") && dot.contains("n2"),
            "{dot}"
        );

        // struct_size 太小必须被拒(前向兼容契约)
        let mut st = LMFlowNodeStats {
            struct_size: 4,
            reserved0: 0,
            node_name: std::ptr::null(),
            kernel_name: std::ptr::null(),
            running: false,
            running_for_us: 0,
            processed: 0,
            errors: 0,
            total_process_us: 0,
            max_process_us: 0,
            packets_in: 0,
            packets_out: 0,
            peak_queue_depth: 0,
            queued: 0,
        };
        assert!(
            !lmflow_graph_node_stats(g, 0, &mut st),
            "struct_size too small should be rejected"
        );
        st.struct_size = std::mem::size_of::<LMFlowNodeStats>() as u32;
        assert!(lmflow_graph_node_stats(g, 0, &mut st));
        // 统计模式的 DOT:标注 + 热力图,经 C ABI 也要能出
        let dot_stats = CStr::from_ptr(lmflow_graph_to_dot_view(g, LMFLOW_DOT_DIAGNOSTICS))
            .to_str()
            .unwrap()
            .to_string();
        assert!(
            dot_stats.contains("digraph lmflow") && dot_stats.contains("pkts"),
            "diagnostics 应标出统计:{dot_stats}"
        );
        let dot_compact = CStr::from_ptr(lmflow_graph_to_dot_view(g, LMFLOW_DOT_COMPACT))
            .to_str()
            .unwrap()
            .to_string();
        assert!(dot_compact.contains("@default\\nCREATED"));
        assert!(!dot_compact.contains("CREATED · 0 pkts"));
        assert!(!dot_compact.contains("ports:"));
        assert!(CStr::from_ptr(lmflow_graph_to_dot_view(g, 99))
            .to_bytes()
            .is_empty());
        assert!(last_error().contains("invalid DOT view"));
        assert_eq!(
            CStr::from_ptr(st.kernel_name).to_str().unwrap(),
            "PassThrough"
        );

        let mut queue_stats = LMFlowInputQueueStats {
            struct_size: 4,
            reserved0: 0,
            node_name: std::ptr::null(),
            port_name: std::ptr::null(),
            producer_name: std::ptr::null(),
            packet_capacity: 0,
            queued_packets: 0,
            queued_bytes: 0,
            reserved_packets: 0,
            peak_queued_packets: 0,
            peak_queued_bytes: 0,
            blocked: false,
            reserved1: [0; 7],
            blocked_for_us: 0,
            block_events: 0,
            total_blocked_us: 0,
        };
        assert!(!lmflow_graph_input_queue_stats(g, 0, 0, &mut queue_stats));
        queue_stats.struct_size = std::mem::size_of::<LMFlowInputQueueStats>() as u32;
        assert!(lmflow_graph_input_queue_stats(g, 0, 0, &mut queue_stats));
        assert_eq!(
            CStr::from_ptr(queue_stats.node_name).to_str().unwrap(),
            "n1"
        );
        assert_eq!(
            CStr::from_ptr(queue_stats.port_name).to_str().unwrap(),
            "in"
        );
        assert_eq!(queue_stats.packet_capacity, 0);
        assert!(!queue_stats.blocked);

        lmflow_graph_free(g);
    }
}

#[test]
fn observer_receives_packets() {
    common::register_test_kernels();

    // 用 Mutex 而非 static mut:后者创建共享引用本身就是坏实践
    static SEEN: std::sync::Mutex<Vec<i32>> = std::sync::Mutex::new(Vec::new());
    unsafe extern "C" fn on_packet(_user: *mut c_void, pkt: LMFlowPacket) {
        if !pkt.payload.is_null() {
            let v = unsafe { *(pkt.payload as *const i32) };
            SEEN.lock().expect("lock poisoned").push(v);
        }
    }

    unsafe {
        let g = lmflow_graph_new();
        let yaml = cs(CONFIG);
        assert_eq!(lmflow_graph_init_from_yaml(g, yaml.as_ptr()), 0);
        let port = cs("out");
        assert_eq!(
            lmflow_graph_observe(g, port.as_ptr(), Some(on_packet), std::ptr::null_mut()),
            0,
            "{}",
            last_error()
        );
        assert_eq!(lmflow_graph_start(g), 0);
        let pin = cs("in");
        let input = lmflow_graph_input(g, pin.as_ptr());
        for i in 0..3i32 {
            assert_eq!(
                lmflow_input_send(input, make_int_packet(i * 10, i as i64)),
                0
            );
            // 每送一个就排干一次,故 observer 收到的顺序是确定的
            assert_eq!(lmflow_graph_wait_until_idle(g), 0);
        }
        lmflow_graph_close_all_inputs(g);
        assert_eq!(lmflow_graph_wait_done(g), 0);
        assert_eq!(
            *SEEN.lock().expect("lock poisoned"),
            vec![0, 10, 20],
            "observer should receive each packet in order"
        );
        lmflow_input_free(input);
        lmflow_graph_free(g);
    }
}

#[test]
fn timestamp_bound_subscriptions_receive_empty_packets_and_done() {
    common::register_test_kernels();

    static SEEN: std::sync::Mutex<Vec<(bool, i64)>> = std::sync::Mutex::new(Vec::new());
    unsafe extern "C" fn on_event(_user: *mut c_void, packet: LMFlowPacket) {
        SEEN.lock()
            .expect("lock poisoned")
            .push((packet.payload.is_null(), packet.timestamp));
    }

    unsafe {
        SEEN.lock().expect("lock poisoned").clear();
        let graph = lmflow_graph_new();
        let yaml = cs(CONFIG);
        assert_eq!(lmflow_graph_init_from_yaml(graph, yaml.as_ptr()), 0);
        let output = cs("out");
        let poller = lmflow_graph_add_poller_ex(graph, output.as_ptr(), true);
        assert!(!poller.is_null(), "{}", last_error());
        assert_eq!(
            lmflow_graph_observe_ex(
                graph,
                output.as_ptr(),
                true,
                Some(on_event),
                std::ptr::null_mut(),
            ),
            0,
            "{}",
            last_error()
        );

        assert_eq!(lmflow_graph_start(graph), 0);
        let input = lmflow_graph_input(graph, c"in".as_ptr());
        assert!(!input.is_null());
        assert_eq!(lmflow_input_send(input, make_int_packet(9, 4)), 0);
        lmflow_graph_close_all_inputs(graph);
        assert_eq!(lmflow_graph_wait_done(graph), 0);

        let mut events = Vec::new();
        let mut packet = LMFlowPacket::default();
        while lmflow_poller_next_status(poller, &mut packet) == 0 {
            events.push((packet.payload.is_null(), packet.timestamp));
            lmflow_packet_drop(&mut packet);
        }
        let expected = vec![(false, 4), (true, 5), (true, lmflow::Timestamp::done().0)];
        assert_eq!(events, expected);
        assert_eq!(*SEEN.lock().expect("lock poisoned"), expected);

        lmflow_input_free(input);
        lmflow_poller_free(poller);
        lmflow_graph_free(graph);
    }
}

#[test]
fn log_callback_receives_engine_messages() {
    use std::sync::atomic::{AtomicUsize, Ordering};
    static COUNT: AtomicUsize = AtomicUsize::new(0);
    unsafe extern "C" fn sink(_u: *mut c_void, _lv: i32, msg: *const c_char) {
        assert!(!msg.is_null());
        COUNT.fetch_add(1, Ordering::SeqCst);
    }
    common::register_test_kernels();
    register_test_kernels();
    unsafe {
        lmflow_set_log_callback(Some(sink), std::ptr::null_mut());
        let g = lmflow_graph_new();
        // 让算子报错,从而触发引擎记录错误日志
        let y = cs(r#"
nodes:
  - { name: "s", kernel: "CAbiI64Pass", input_ports: ["in"], output_ports: ["out"] }
input_ports: ["in"]
output_ports: ["out"]
"#);
        assert_eq!(lmflow_graph_init_from_yaml(g, y.as_ptr()), 0);
        assert_eq!(lmflow_graph_start(g), 0);
        let pin = cs("in");
        let input = lmflow_graph_input(g, pin.as_ptr());
        // type_id 与契约声明的 int 不符 → 引擎记录错误
        let mut bad = make_int_packet(1, 0);
        let custom_name = c"lmflow.test.LogMismatch";
        let custom_type = lmflow_type_id(custom_name.as_ptr());
        assert_eq!(
            lmflow_register_type_descriptor(
                custom_type,
                custom_name.as_ptr(),
                std::mem::size_of::<i32>(),
                std::mem::align_of::<i32>(),
            ),
            0
        );
        bad.type_id = custom_type;
        let _ = lmflow_input_send(input, bad);
        let _ = lmflow_graph_wait_until_idle(g);
        assert!(
            COUNT.load(Ordering::SeqCst) > 0,
            "errors should surface through the log callback"
        );
        // 图级错误文本必须能拿到(lmflow_last_error 是线程局部的,拿不到工作线程的)
        let ge = CStr::from_ptr(lmflow_graph_last_error(g))
            .to_string_lossy()
            .into_owned();
        assert!(ge.contains("type mismatch"), "graph-level error: {ge}");
        lmflow_input_free(input);
        lmflow_graph_free(g);
        lmflow_set_log_callback(None, std::ptr::null_mut());
    }
}

/// `try_next_status` 的 `CLOSED` 语义:**队列排空之后**才是 `CLOSED`。边已关闭但队列里还有包
/// 时必须继续给包(`OK`),不能报流结束 —— 否则 C 侧一见 `CLOSED` 就停止排空,包就丢了。
///
/// 这是**契约测试,不是回归测试**:它在修复前也通过(那种状态下 `try_next_result` 顶部的
/// `pop` 直接命中)。真正被修掉的竞争发生在 `try_next_result` 返回 `Ok(None)` 与随后那次
/// 独立的 `is_closed()` 之间的几条指令里,不往生产代码塞注入点没法稳定复现。此处锁住的是
/// 对外可见的语义:`CLOSED` ⟺ 已关闭**且**已排空。
///
/// 「此刻确实已关闭」由最后那句 `CLOSED` 断言反证:边若没关,排空后返回的会是
/// `WOULD_BLOCK`(5) 而不是 `CLOSED`(8);而 `wait_done` 已返回、其间没有任何生产,
/// 所以前面三次 `OK` 也处在同一个已关闭状态下。ABI 没有导出 `is_closed`,故只能这样断言。
#[test]
fn try_next_status_reports_closed_only_after_the_queue_drains() {
    register_test_kernels();
    unsafe {
        let graph = lmflow_graph_new();
        let yaml = cs(r#"
executors:
  - { name: host, type: DelegatingExecutor }
nodes:
  - { name: pass, kernel: PassThrough, executor: host, input_ports: [in], output_ports: [out] }
input_ports: [in]
output_ports: [out]
"#);
        assert_eq!(lmflow_graph_init_from_yaml(graph, yaml.as_ptr()), 0);
        let output = cs("out");
        let poller = lmflow_graph_add_poller(graph, output.as_ptr());
        assert!(!poller.is_null());
        assert_eq!(lmflow_graph_start(graph), 0);
        let input_name = cs("in");
        let input = lmflow_graph_input(graph, input_name.as_ptr());
        const N: i32 = 3;
        for i in 0..N {
            assert_eq!(lmflow_input_send(input, make_int_packet(i, i as i64)), 0);
        }
        // 先关边、再把图跑完:此刻 poller 的 closed 已置位,而 N 个包全在队列里 —— 正是
        // 「已关闭但未排空」这个必须返回 OK 的状态。
        lmflow_graph_close_all_inputs(graph);
        assert_eq!(lmflow_graph_wait_done(graph), 0);

        for i in 0..N {
            let mut packet = LMFlowPacket::default();
            assert_eq!(
                lmflow_poller_try_next_status(poller, &mut packet),
                0,
                "第 {i} 个包:边已关闭但队列非空,必须返回 OK 而不是 CLOSED"
            );
            assert_eq!(*(packet.payload as *const i32), i);
            lmflow_packet_drop(&mut packet);
        }

        let mut packet = LMFlowPacket::default();
        assert_eq!(
            lmflow_poller_try_next_status(poller, &mut packet),
            8,
            "排空之后才是 CLOSED"
        );

        // A late cancel must preserve an already terminated graph's normal EOF.
        lmflow_graph_cancel(graph);
        assert_eq!(
            lmflow_poller_try_next_status(poller, &mut packet),
            8,
            "正常完成后的 cancel 不应把 EOF 改成 CANCELLED"
        );

        lmflow_input_free(input);
        lmflow_poller_free(poller);
        lmflow_graph_free(graph);
    }
}
