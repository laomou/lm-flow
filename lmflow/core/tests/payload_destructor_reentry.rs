//! Regression tests for Issue #186-3: foreign payload destructors must run
//! after the corresponding queue lock has been released.

mod common;

use std::ffi::c_void;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{mpsc, Arc, Once, OnceLock};
use std::thread;
use std::time::Duration;

use lmflow::packet::{fnv1a_type_id, register_type_descriptor};
use lmflow::{
    register_kernel, Graph, Kernel, KernelContract, KernelCtx, Packet, Poller, PollerOptions,
    PollerOverflow, Result, Timestamp,
};

const TIMEOUT: Duration = Duration::from_secs(5);

fn init() {
    static ONCE: Once = Once::new();
    ONCE.call_once(|| {
        common::register_test_kernels();
        register_kernel::<TwoInputSink>("QueueDestructorTwoInputSink").unwrap();
        for name in [
            "lmflow.test.QueueDestructorFixedSize",
            "lmflow.test.QueueDestructorDropOldest",
            "lmflow.test.QueueDestructorLatest",
            "lmflow.test.QueueDestructorClear",
            "lmflow.test.QueueDestructorResetDump",
        ] {
            register_type_descriptor(fnv1a_type_id(name), name, 1, 1).unwrap();
        }
    });
}

unsafe extern "C" fn drop_foreign(ptr: *mut c_void) {
    // Freeing a foreign payload is intentionally the only operation common to
    // all probes. Each test wraps this with its own reentry callback below.
    drop(unsafe { Box::from_raw(ptr as *mut u8) });
}

fn run_with_timeout<F, T>(label: &str, operation: F) -> T
where
    F: FnOnce() -> T + Send + 'static,
    T: Send + 'static,
{
    let (sender, receiver) = mpsc::channel();
    let handle = thread::spawn(move || {
        let result = operation();
        let _ = sender.send(result);
    });
    match receiver.recv_timeout(TIMEOUT) {
        Ok(result) => {
            handle.join().expect("operation thread panicked");
            result
        }
        Err(error) => panic!("{label} did not finish within {TIMEOUT:?}: {error}"),
    }
}

#[derive(Default)]
struct TwoInputSink;

impl Kernel for TwoInputSink {
    fn get_contract(contract: &mut KernelContract) {
        contract.input_any(0);
        contract.input_any(1);
    }

    fn process(&mut self, _context: &mut KernelCtx) -> Result<()> {
        Ok(())
    }
}

fn graph() -> Graph {
    common::graph_from_yaml(
        r#"
nodes:
  - { name: pass, kernel: PassThrough, input_ports: [in], output_ports: [out] }
input_ports: [in]
output_ports: [out]
"#,
    )
    .unwrap()
}

fn finish(graph: &Graph) {
    graph.close_all_inputs();
    graph.wait_done_timeout(TIMEOUT).unwrap();
}

static FIXED_SIZE_GRAPH: OnceLock<Arc<Graph>> = OnceLock::new();
static FIXED_SIZE_REENTERED: AtomicBool = AtomicBool::new(false);

unsafe extern "C" fn fixed_size_drop(ptr: *mut c_void) {
    let reentered = FIXED_SIZE_GRAPH
        .get()
        .expect("fixed-size graph was not installed")
        .input_queue_stats(0, 0)
        .is_some();
    if reentered {
        FIXED_SIZE_REENTERED.store(true, Ordering::SeqCst);
    }
    unsafe { drop_foreign(ptr) };
}

fn fixed_size_packet() -> Packet {
    unsafe {
        Packet::from_foreign(
            Box::into_raw(Box::new(0u8)) as *mut c_void,
            fnv1a_type_id("lmflow.test.QueueDestructorFixedSize"),
            Some(fixed_size_drop),
        )
    }
}

#[test]
fn fixed_size_eviction_drops_payload_after_input_queue_unlock() {
    init();
    let graph = Arc::new(
        common::graph_from_yaml(
            r#"
executors:
  - { name: host, type: DelegatingExecutor }
nodes:
  - name: sink
    kernel: QueueDestructorTwoInputSink
    executor: host
    input_ports: [in, gate]
    output_ports: []
    input_policy: { type: fixed_size, capacity: 1 }
input_ports: [in, gate]
"#,
        )
        .unwrap(),
    );
    FIXED_SIZE_GRAPH.set(Arc::clone(&graph)).unwrap();
    FIXED_SIZE_REENTERED.store(false, Ordering::SeqCst);
    graph.start().unwrap();

    let producer = Arc::clone(&graph);
    run_with_timeout("fixed-size eviction", move || {
        let input = producer.input("in").unwrap();
        input.send(fixed_size_packet().at(Timestamp(0))).unwrap();
        assert_eq!(
            producer.input_queue_stats(0, 0).unwrap().queued_packets,
            1,
            "first packet was not queued"
        );
        input.send(fixed_size_packet().at(Timestamp(1))).unwrap();
    });

    assert!(
        FIXED_SIZE_REENTERED.load(Ordering::SeqCst),
        "evicted payload destructor did not reenter input_queue_stats"
    );
    assert_eq!(graph.input_queue_stats(0, 0).unwrap().queued_packets, 1);
    finish(&graph);
}

static DROP_OLDEST_POLLER: OnceLock<Arc<Poller>> = OnceLock::new();
static DROP_OLDEST_REENTERED: AtomicBool = AtomicBool::new(false);

unsafe extern "C" fn drop_oldest_drop(ptr: *mut c_void) {
    if !DROP_OLDEST_POLLER
        .get()
        .expect("drop-oldest poller was not installed")
        .is_empty()
    {
        DROP_OLDEST_REENTERED.store(true, Ordering::SeqCst);
    }
    unsafe { drop_foreign(ptr) };
}

fn drop_oldest_packet() -> Packet {
    unsafe {
        Packet::from_foreign(
            Box::into_raw(Box::new(0u8)) as *mut c_void,
            fnv1a_type_id("lmflow.test.QueueDestructorDropOldest"),
            Some(drop_oldest_drop),
        )
    }
}

#[test]
fn poller_drop_oldest_drops_payload_after_queue_unlock() {
    init();
    let graph = Arc::new(graph());
    let poller = Arc::new(
        graph
            .add_poller_with_options("out", PollerOptions::new(1, PollerOverflow::DropOldest))
            .unwrap(),
    );
    DROP_OLDEST_POLLER.set(Arc::clone(&poller)).unwrap();
    DROP_OLDEST_REENTERED.store(false, Ordering::SeqCst);
    graph.start().unwrap();

    graph
        .input("in")
        .unwrap()
        .send(drop_oldest_packet().at(Timestamp(0)))
        .unwrap();
    graph.wait_until_idle_timeout(TIMEOUT).unwrap();
    assert!(!poller.is_empty());

    let producer = Arc::clone(&graph);
    run_with_timeout("poller DropOldest eviction", move || {
        producer
            .input("in")
            .unwrap()
            .send(drop_oldest_packet().at(Timestamp(1)))
            .unwrap();
        producer.wait_until_idle_timeout(TIMEOUT).unwrap();
    });

    assert!(
        DROP_OLDEST_REENTERED.load(Ordering::SeqCst),
        "drop-oldest payload destructor did not reenter Poller::is_empty"
    );
    while poller.try_next().is_some() {}
    finish(&graph);
}

static LATEST_POLLER: OnceLock<Arc<Poller>> = OnceLock::new();
static LATEST_REENTERED: AtomicBool = AtomicBool::new(false);

unsafe extern "C" fn latest_drop(ptr: *mut c_void) {
    if !LATEST_POLLER
        .get()
        .expect("latest poller was not installed")
        .is_empty()
    {
        LATEST_REENTERED.store(true, Ordering::SeqCst);
    }
    unsafe { drop_foreign(ptr) };
}

fn latest_packet() -> Packet {
    unsafe {
        Packet::from_foreign(
            Box::into_raw(Box::new(0u8)) as *mut c_void,
            fnv1a_type_id("lmflow.test.QueueDestructorLatest"),
            Some(latest_drop),
        )
    }
}

#[test]
fn poller_latest_drops_payload_after_queue_unlock() {
    init();
    let graph = Arc::new(graph());
    let poller = Arc::new(
        graph
            .add_poller_with_options("out", PollerOptions::new(1, PollerOverflow::Latest))
            .unwrap(),
    );
    LATEST_POLLER.set(Arc::clone(&poller)).unwrap();
    LATEST_REENTERED.store(false, Ordering::SeqCst);
    graph.start().unwrap();

    graph
        .input("in")
        .unwrap()
        .send(latest_packet().at(Timestamp(0)))
        .unwrap();
    graph.wait_until_idle_timeout(TIMEOUT).unwrap();
    assert!(!poller.is_empty());

    let producer = Arc::clone(&graph);
    run_with_timeout("poller Latest eviction", move || {
        producer
            .input("in")
            .unwrap()
            .send(latest_packet().at(Timestamp(1)))
            .unwrap();
        producer.wait_until_idle_timeout(TIMEOUT).unwrap();
    });

    assert!(
        LATEST_REENTERED.load(Ordering::SeqCst),
        "latest payload destructor did not reenter Poller::is_empty"
    );
    while poller.try_next().is_some() {}
    finish(&graph);
}

static CLEAR_POLLER: OnceLock<Arc<Poller>> = OnceLock::new();
static CLEAR_REENTERED: AtomicBool = AtomicBool::new(false);

unsafe extern "C" fn clear_drop(ptr: *mut c_void) {
    if CLEAR_POLLER
        .get()
        .expect("clear poller was not installed")
        .is_empty()
    {
        CLEAR_REENTERED.store(true, Ordering::SeqCst);
    }
    unsafe { drop_foreign(ptr) };
}

fn clear_packet() -> Packet {
    unsafe {
        Packet::from_foreign(
            Box::into_raw(Box::new(0u8)) as *mut c_void,
            fnv1a_type_id("lmflow.test.QueueDestructorClear"),
            Some(clear_drop),
        )
    }
}

#[test]
fn poller_clear_drops_payload_after_queue_unlock() {
    init();
    let graph = Arc::new(graph());
    let poller = Arc::new(graph.add_poller("out").unwrap());
    CLEAR_POLLER.set(Arc::clone(&poller)).unwrap();
    CLEAR_REENTERED.store(false, Ordering::SeqCst);
    graph.start().unwrap();

    graph
        .input("in")
        .unwrap()
        .send(clear_packet().at(Timestamp(0)))
        .unwrap();
    graph.wait_until_idle_timeout(TIMEOUT).unwrap();
    assert!(!poller.is_empty());
    finish(&graph);
    assert_eq!(graph.state(), lmflow::State::Terminated);

    let reset_graph = Arc::clone(&graph);
    run_with_timeout("poller clear during reset", move || {
        reset_graph.reset().unwrap();
    });

    assert!(
        CLEAR_REENTERED.load(Ordering::SeqCst),
        "clear payload destructor did not reenter Poller::is_empty"
    );
    assert!(poller.is_empty());
    assert_eq!(graph.state(), lmflow::State::Initialized);
}

static RESET_DUMP_GRAPH: OnceLock<Arc<Graph>> = OnceLock::new();
static RESET_DUMP_REENTERED: AtomicBool = AtomicBool::new(false);

unsafe extern "C" fn reset_dump_drop(ptr: *mut c_void) {
    let dump = RESET_DUMP_GRAPH
        .get()
        .expect("reset dump graph was not installed")
        .dump();
    if dump.contains("graph state=") {
        RESET_DUMP_REENTERED.store(true, Ordering::SeqCst);
    }
    unsafe { drop_foreign(ptr) };
}

fn reset_dump_packet() -> Packet {
    unsafe {
        Packet::from_foreign(
            Box::into_raw(Box::new(0u8)) as *mut c_void,
            fnv1a_type_id("lmflow.test.QueueDestructorResetDump"),
            Some(reset_dump_drop),
        )
    }
}

#[test]
fn reset_drops_poller_payloads_after_releasing_poller_list_lock() {
    init();
    let graph = Arc::new(graph());
    let poller = Arc::new(graph.add_poller("out").unwrap());
    RESET_DUMP_GRAPH.set(Arc::clone(&graph)).unwrap();
    RESET_DUMP_REENTERED.store(false, Ordering::SeqCst);
    graph.start().unwrap();

    graph
        .input("in")
        .unwrap()
        .send(reset_dump_packet().at(Timestamp(0)))
        .unwrap();
    graph.wait_until_idle_timeout(TIMEOUT).unwrap();
    assert!(!poller.is_empty());
    finish(&graph);
    assert_eq!(graph.state(), lmflow::State::Terminated);

    let reset_graph = Arc::clone(&graph);
    run_with_timeout("poller reset with dump reentry", move || {
        reset_graph.reset().unwrap();
    });

    assert!(
        RESET_DUMP_REENTERED.load(Ordering::SeqCst),
        "reset payload destructor did not reenter Graph::dump"
    );
    assert!(poller.is_empty());
    assert_eq!(graph.state(), lmflow::State::Initialized);
}
