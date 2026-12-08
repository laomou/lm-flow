//! Regression tests for graph-wide lifecycle exclusivity.

use std::ffi::c_void;
use std::sync::mpsc;
use std::sync::{Condvar, Mutex, Once, OnceLock};
use std::thread;
use std::time::Duration;

use lmflow::packet::{fnv1a_type_id, register_type_descriptor};
use lmflow::{
    register_kernel, Error, Graph, Kernel, KernelContract, KernelCtx, Packet, Result, State,
    Timestamp,
};

struct TestGate {
    entered: Mutex<bool>,
    released: Mutex<bool>,
    changed: Condvar,
}

impl TestGate {
    fn new() -> Self {
        Self {
            entered: Mutex::new(false),
            released: Mutex::new(false),
            changed: Condvar::new(),
        }
    }

    fn enter_and_wait(&self) {
        *self.entered.lock().unwrap() = true;
        self.changed.notify_all();
        let mut released = self.released.lock().unwrap();
        while !*released {
            released = self.changed.wait(released).unwrap();
        }
    }

    fn wait_until_entered(&self, timeout: Duration) -> bool {
        let entered = self.entered.lock().unwrap();
        let (entered, _) = self
            .changed
            .wait_timeout_while(entered, timeout, |entered| !*entered)
            .unwrap();
        *entered
    }

    fn release(&self) {
        *self.released.lock().unwrap() = true;
        self.changed.notify_all();
    }
}

static START_GATE: OnceLock<TestGate> = OnceLock::new();
static RESET_GATE: OnceLock<TestGate> = OnceLock::new();

fn start_gate() -> &'static TestGate {
    START_GATE.get_or_init(TestGate::new)
}

fn reset_gate() -> &'static TestGate {
    RESET_GATE.get_or_init(TestGate::new)
}

const CUSTOM_TYPE_NAME: &str = "lmflow.test.LifecycleExclusivityPayload";

fn custom_type_id() -> u64 {
    fnv1a_type_id(CUSTOM_TYPE_NAME)
}

#[derive(Default)]
struct BlockingOpen;

impl Kernel for BlockingOpen {
    fn get_contract(contract: &mut KernelContract) {
        contract.input_any(0);
        contract.output_any(0);
    }

    fn open(&mut self, _context: &mut KernelCtx) -> lmflow::Result<()> {
        start_gate().enter_and_wait();
        Ok(())
    }

    fn process(&mut self, context: &mut KernelCtx) -> lmflow::Result<()> {
        context.forward(0, 0)
    }
}

#[derive(Default)]
struct TypedPassThrough;

impl Kernel for TypedPassThrough {
    fn get_contract(contract: &mut KernelContract) {
        contract.input_type(0, custom_type_id());
        contract.output_type(0, custom_type_id());
    }

    fn process(&mut self, context: &mut KernelCtx) -> lmflow::Result<()> {
        context.forward(0, 0)
    }
}

unsafe extern "C" fn blocking_drop(pointer: *mut c_void) {
    reset_gate().enter_and_wait();
    drop(Box::from_raw(pointer as *mut u8));
}

fn register_test_items() {
    static ONCE: Once = Once::new();
    ONCE.call_once(|| {
        register_kernel::<BlockingOpen>("LifecycleBlockingOpen").unwrap();
        register_kernel::<TypedPassThrough>("LifecycleTypedPassThrough").unwrap();
        register_type_descriptor(custom_type_id(), CUSTOM_TYPE_NAME, 1, 1).unwrap();
    });
}

fn graph(kernel: &str) -> Graph {
    Graph::from_yaml(&format!(
        r#"
executors: [{{name: host, type: DelegatingExecutor}}]
nodes:
  - {{name: pass, kernel: {kernel}, executor: host, input_ports: [in], output_ports: [out]}}
input_ports: [in]
output_ports: [out]
"#
    ))
    .unwrap()
}

fn assert_lifecycle_error<T: std::fmt::Debug>(result: Result<T>) {
    match result {
        Err(Error::State(message)) => {
            assert!(message.contains("lifecycle operation"), "{message}");
        }
        other => panic!("expected lifecycle state error, got {other:?}"),
    }
}

#[test]
fn concurrent_prestart_registrations_remain_allowed() {
    register_test_items();
    let graph = std::sync::Arc::new(graph("LifecycleTypedPassThrough"));
    let mut threads = Vec::new();
    for index in 0..8 {
        let graph = graph.clone();
        threads.push(thread::spawn(move || -> Result<()> {
            graph.add_poller("out").map(|_| ())?;
            graph.observe("out", |_| {})?;
            graph.set_side_packet(&format!("side-{index}"), Packet::from_i64(index))
        }));
    }
    for thread in threads {
        thread.join().unwrap().unwrap();
    }
}

#[test]
fn start_is_exclusive_and_rejects_registration_during_open() {
    register_test_items();
    let graph = std::sync::Arc::new(graph("LifecycleBlockingOpen"));
    let output = graph.add_poller("out").unwrap();

    let first = thread::spawn({
        let graph = graph.clone();
        move || graph.start()
    });
    assert!(
        start_gate().wait_until_entered(Duration::from_secs(2)),
        "first start did not enter Open"
    );

    let (sender, receiver) = mpsc::channel();
    let second = thread::spawn({
        let graph = graph.clone();
        move || {
            let _ = sender.send(graph.start());
        }
    });
    let second_start = receiver.recv_timeout(Duration::from_secs(1));

    let reset_during_start = graph.reset();
    let side_packet_during_start = graph.set_side_packet("late", Packet::from_i64(1));
    let poller_during_start = graph.add_poller("out").map(|_| ());
    let observer_during_start = graph.observe("out", |_| {});

    start_gate().release();
    first.join().unwrap().unwrap();
    second.join().unwrap();

    assert_lifecycle_error(second_start.expect("second start blocked on the lifecycle token"));
    assert_lifecycle_error(reset_during_start);
    assert_lifecycle_error(side_packet_during_start);
    assert_lifecycle_error(poller_during_start);
    assert_lifecycle_error(observer_during_start);

    graph
        .input("in")
        .unwrap()
        .send(Packet::from_i64(7).at(Timestamp(0)))
        .unwrap();
    graph.close_all_inputs();
    graph.wait_done_timeout(Duration::from_secs(2)).unwrap();
    assert_eq!(output.try_next().unwrap().as_i64(), Some(7));
    assert_eq!(graph.state(), State::Terminated);
}

#[test]
fn reset_is_exclusive_while_dropping_poller_payloads() {
    register_test_items();
    let graph = std::sync::Arc::new(graph("LifecycleTypedPassThrough"));
    let output = graph.add_poller("out").unwrap();
    graph.start().unwrap();

    let pointer = Box::into_raw(Box::new(0u8)) as *mut c_void;
    let packet = unsafe { Packet::from_foreign(pointer, custom_type_id(), Some(blocking_drop)) }
        .at(Timestamp(0));
    graph.input("in").unwrap().send(packet).unwrap();
    graph.close_all_inputs();
    graph.wait_done_timeout(Duration::from_secs(2)).unwrap();
    assert!(!output.is_empty());
    assert_eq!(graph.state(), State::Terminated);

    let first = thread::spawn({
        let graph = graph.clone();
        move || graph.reset()
    });
    assert!(
        reset_gate().wait_until_entered(Duration::from_secs(2)),
        "first reset did not reach the foreign payload destructor"
    );

    let (sender, receiver) = mpsc::channel();
    let second = thread::spawn({
        let graph = graph.clone();
        move || {
            let _ = sender.send(graph.reset());
        }
    });
    let second_reset = receiver.recv_timeout(Duration::from_secs(1));

    reset_gate().release();
    first.join().unwrap().unwrap();
    second.join().unwrap();

    assert_lifecycle_error(second_reset.expect("second reset blocked on the lifecycle token"));
    assert_eq!(graph.state(), State::Initialized);

    graph.start().unwrap();
    graph.close_all_inputs();
    graph.wait_done_timeout(Duration::from_secs(2)).unwrap();
    assert!(output.try_next().is_none());
}
