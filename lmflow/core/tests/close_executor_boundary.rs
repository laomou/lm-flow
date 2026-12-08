mod common;

use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::{mpsc, Arc, Condvar, Mutex, OnceLock};
use std::time::Duration;

use lmflow::{register_kernel, Graph, Kernel, KernelContract, KernelCtx, Packet, State, Timestamp};

#[derive(Default)]
struct BlockingCloseSink;

static BLOCKING_CLOSE_GATE: OnceLock<Gate> = OnceLock::new();

struct Gate {
    state: Mutex<(bool, bool)>,
    changed: Condvar,
    closes: AtomicUsize,
}

impl Gate {
    fn new() -> Self {
        Self {
            state: Mutex::new((false, false)),
            changed: Condvar::new(),
            closes: AtomicUsize::new(0),
        }
    }
}

impl Kernel for BlockingCloseSink {
    fn get_contract(contract: &mut KernelContract) {
        contract.input_any(0);
    }

    fn process(&mut self, _context: &mut KernelCtx) -> lmflow::Result<()> {
        Ok(())
    }

    fn close(&mut self, _context: &mut KernelCtx) -> lmflow::Result<()> {
        let gate = BLOCKING_CLOSE_GATE
            .get()
            .expect("blocking close gate must be installed");
        if gate.closes.fetch_add(1, Ordering::SeqCst) == 0 {
            let mut state = gate.state.lock().unwrap();
            state.0 = true;
            gate.changed.notify_all();
            while !state.1 {
                state = gate.changed.wait(state).unwrap();
            }
        }
        Ok(())
    }
}

#[test]
fn concurrent_pump_steps_cannot_run_two_delegated_closes() {
    common::register_test_kernels();
    register_kernel::<BlockingCloseSink>("CloseBoundaryBlockingSink").unwrap();
    let gate = BLOCKING_CLOSE_GATE.get_or_init(Gate::new);
    let graph = Arc::new(
        Graph::from_yaml(
            "executors: [{name: host, type: DelegatingExecutor}]
nodes:
  - {kernel: CloseBoundaryBlockingSink, executor: host, input_ports: [a], output_ports: []}
  - {kernel: CloseBoundaryBlockingSink, executor: host, input_ports: [b], output_ports: []}
input_ports: [a, b]",
        )
        .unwrap(),
    );
    graph.start().unwrap();
    graph.close_all_inputs();

    let first_graph = graph.clone();
    let first = std::thread::spawn(move || first_graph.pump_step());
    let state = gate.state.lock().unwrap();
    let (state, timeout) = gate
        .changed
        .wait_timeout_while(state, Duration::from_secs(2), |state| !state.0)
        .unwrap();
    let entered = state.0 && !timeout.timed_out();
    drop(state);

    let mut second_finished = true;
    if entered {
        let second_graph = graph.clone();
        let (done_tx, done_rx) = mpsc::channel();
        let second = std::thread::spawn(move || {
            for _ in 0..4 {
                if !second_graph.pump_step() {
                    break;
                }
            }
            let _ = done_tx.send(());
        });
        // A broken implementation that blocks on the serial token must fail the
        // regression instead of hanging the test binary before the gate opens.
        second_finished = done_rx.recv_timeout(Duration::from_secs(1)).is_ok();
        if second_finished {
            second.join().unwrap();
        }
    }

    let observed = gate.closes.load(Ordering::SeqCst);
    gate.state.lock().unwrap().1 = true;
    gate.changed.notify_all();
    first.join().unwrap();

    assert!(entered, "first delegated Close did not start");
    assert!(
        second_finished,
        "second pump_step blocked behind delegated Close"
    );
    assert_eq!(observed, 1, "a second delegated Close ran concurrently");
    graph.wait_done_timeout(Duration::from_secs(2)).unwrap();
    assert_eq!(graph.state(), State::Terminated);
}

#[derive(Default)]
struct CountingCloseSink;

static COUNTING_CLOSES: AtomicUsize = AtomicUsize::new(0);

impl Kernel for CountingCloseSink {
    fn get_contract(contract: &mut KernelContract) {
        contract.input_any(0);
    }

    fn process(&mut self, _context: &mut KernelCtx) -> lmflow::Result<()> {
        Ok(())
    }

    fn close(&mut self, _context: &mut KernelCtx) -> lmflow::Result<()> {
        COUNTING_CLOSES.fetch_add(1, Ordering::SeqCst);
        Ok(())
    }
}

#[test]
fn one_pump_step_runs_at_most_one_delegated_close() {
    common::register_test_kernels();
    register_kernel::<CountingCloseSink>("CloseBoundaryCountingSink").unwrap();
    COUNTING_CLOSES.store(0, Ordering::SeqCst);
    let graph = Arc::new(
        Graph::from_yaml(
            "executors: [{name: host, type: DelegatingExecutor}]
nodes:
  - {kernel: CloseBoundaryCountingSink, executor: host, input_ports: [a], output_ports: []}
  - {kernel: CloseBoundaryCountingSink, executor: host, input_ports: [b], output_ports: []}
input_ports: [a, b]",
        )
        .unwrap(),
    );
    graph.start().unwrap();
    graph.close_all_inputs();

    assert_eq!(graph.pump_steps(1), 1);
    assert_eq!(COUNTING_CLOSES.load(Ordering::SeqCst), 1);
    graph.wait_done_timeout(Duration::from_secs(2)).unwrap();
    assert_eq!(COUNTING_CLOSES.load(Ordering::SeqCst), 2);
    assert_eq!(graph.state(), State::Terminated);
}

#[derive(Default)]
struct ProcessCloseSink;

static PROCESS_CALLS: AtomicUsize = AtomicUsize::new(0);
static PROCESS_CLOSES: AtomicUsize = AtomicUsize::new(0);

impl Kernel for ProcessCloseSink {
    fn get_contract(contract: &mut KernelContract) {
        contract.input_any(0);
    }

    fn process(&mut self, _context: &mut KernelCtx) -> lmflow::Result<()> {
        PROCESS_CALLS.fetch_add(1, Ordering::SeqCst);
        Ok(())
    }

    fn close(&mut self, _context: &mut KernelCtx) -> lmflow::Result<()> {
        PROCESS_CLOSES.fetch_add(1, Ordering::SeqCst);
        Ok(())
    }
}

#[test]
fn delegated_process_and_close_use_separate_pump_steps() {
    common::register_test_kernels();
    register_kernel::<ProcessCloseSink>("CloseBoundaryProcessSink").unwrap();
    PROCESS_CALLS.store(0, Ordering::SeqCst);
    PROCESS_CLOSES.store(0, Ordering::SeqCst);
    let graph = Arc::new(
        Graph::from_yaml(
            "executors: [{name: host, type: DelegatingExecutor}]
nodes:
  - {kernel: CloseBoundaryProcessSink, executor: host, input_ports: [a], output_ports: []}
input_ports: [a]",
        )
        .unwrap(),
    );
    graph.start().unwrap();
    graph
        .input("a")
        .unwrap()
        .send(Packet::from_i64(1).at(Timestamp(0)))
        .unwrap();
    graph.close_all_inputs();

    assert!(graph.pump_step());
    assert_eq!(PROCESS_CALLS.load(Ordering::SeqCst), 1);
    assert_eq!(PROCESS_CLOSES.load(Ordering::SeqCst), 0);
    assert!(graph.pump_step());
    assert_eq!(PROCESS_CLOSES.load(Ordering::SeqCst), 1);
    graph.wait_done_timeout(Duration::from_secs(2)).unwrap();
    assert_eq!(graph.state(), State::Terminated);
}

#[derive(Default)]
struct CloseStarvationSink;

static STARVED_CLOSES: AtomicUsize = AtomicUsize::new(0);

impl Kernel for CloseStarvationSink {
    fn get_contract(contract: &mut KernelContract) {
        contract.input_any(0);
    }

    fn process(&mut self, _context: &mut KernelCtx) -> lmflow::Result<()> {
        Ok(())
    }

    fn close(&mut self, _context: &mut KernelCtx) -> lmflow::Result<()> {
        STARVED_CLOSES.fetch_add(1, Ordering::SeqCst);
        Ok(())
    }
}

#[derive(Default)]
struct CloseStarvationBusySink;

impl Kernel for CloseStarvationBusySink {
    fn get_contract(contract: &mut KernelContract) {
        contract.input_any(0);
    }

    fn process(&mut self, _context: &mut KernelCtx) -> lmflow::Result<()> {
        Ok(())
    }
}

#[test]
fn delegated_close_is_not_starved_regardless_of_close_order() {
    common::register_test_kernels();
    register_kernel::<CloseStarvationSink>("CloseStarvationSink").unwrap();
    register_kernel::<CloseStarvationBusySink>("CloseStarvationBusySink").unwrap();

    for close_before_start in [false, true] {
        STARVED_CLOSES.store(0, Ordering::SeqCst);
        let graph = Graph::from_yaml(
            "max_queue_size: 1000000\nexecutors: [{name: host, type: DelegatingExecutor}]\nnodes:\n  - {kernel: CloseStarvationSink, executor: host, input_ports: [a], output_ports: []}\n  - {kernel: CloseStarvationBusySink, executor: host, input_ports: [b], output_ports: []}\ninput_ports: [a, b]",
        )
        .unwrap();
        if close_before_start {
            graph.close_input("a").unwrap();
        }
        graph.start().unwrap();
        if !close_before_start {
            graph
                .input("a")
                .unwrap()
                .send(Packet::from_i64(1).at(Timestamp(0)))
                .unwrap();
        }
        for timestamp in 0..1100 {
            graph
                .input("b")
                .unwrap()
                .send(Packet::from_i64(1).at(Timestamp(timestamp)))
                .unwrap();
        }
        graph.close_all_inputs();

        assert_eq!(graph.pump_steps(1000), 1000);
        assert_eq!(
            STARVED_CLOSES.load(Ordering::SeqCst),
            1,
            "a finished branch must close while another branch still has Process work (close_before_start={close_before_start})"
        );
        graph.wait_done_timeout(Duration::from_secs(2)).unwrap();
        assert_eq!(graph.state(), State::Terminated);
    }
}
