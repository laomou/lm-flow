mod common;
use lmflow::{register_kernel, Error, Graph, Kernel, KernelContract, KernelCtx, Packet, Timestamp};
use std::sync::{
    atomic::{AtomicUsize, Ordering},
    mpsc,
};
use std::time::Duration;

fn graph(executor: &str) -> Graph {
    common::graph_from_yaml(&format!(
        "executors: [{{name: host, type: {executor}}}]
nodes: [{{kernel: PassThrough, executor: host, input_ports: [in], output_ports: [out]}}]
input_ports: [in]
output_ports: [out]"
    ))
    .unwrap()
}

#[test]
fn retained_handles_are_closed_after_drop_for_both_executors() {
    for executor in ["ThreadPoolExecutor", "DelegatingExecutor"] {
        let graph = graph(executor);
        let input = graph.input("in").unwrap();
        let poller = graph.add_poller("out").unwrap();
        graph.start().unwrap();
        // Leave queued input behind while scheduling is paused.
        graph.pause();
        input.send(Packet::from_i64(1).at(Timestamp(0))).unwrap();
        drop(graph);
        assert!(matches!(
            input.send(Packet::from_i64(2).at(Timestamp(1))),
            Err(Error::Closed | Error::Cancelled)
        ));
        assert!(poller.is_closed());
        assert!(matches!(poller.next_result(), Err(Error::Cancelled)));
    }
}

#[test]
fn dropping_graph_wakes_waiting_poller() {
    let graph = graph("ThreadPoolExecutor");
    let poller = graph.add_poller("out").unwrap();
    graph.start().unwrap();
    let (ready_tx, ready_rx) = mpsc::channel();
    let (done_tx, done_rx) = mpsc::channel();
    let waiter = std::thread::spawn(move || {
        ready_tx.send(()).unwrap();
        done_tx
            .send(poller.next_timeout(Duration::from_secs(2)))
            .unwrap();
    });
    ready_rx.recv().unwrap();
    drop(graph);
    let result = done_rx
        .recv_timeout(Duration::from_secs(1))
        .expect("drop must wake the poller");
    assert!(matches!(result, Err(Error::Cancelled)));
    waiter.join().unwrap();
}

static CLOSES: AtomicUsize = AtomicUsize::new(0);
#[derive(Default)]
struct CloseProbe;
impl Kernel for CloseProbe {
    fn get_contract(c: &mut KernelContract) {
        c.input_any(0);
    }
    fn process(&mut self, _: &mut KernelCtx) -> lmflow::Result<()> {
        Ok(())
    }
    fn close(&mut self, _: &mut KernelCtx) -> lmflow::Result<()> {
        CLOSES.fetch_add(1, Ordering::SeqCst);
        Ok(())
    }
}
#[test]
fn close_runs_at_graph_drop_without_waiting_for_retained_input() {
    register_kernel::<CloseProbe>("DropCloseProbe").unwrap();
    let graph =
        Graph::from_yaml("nodes: [{kernel: DropCloseProbe, input_ports: [in]}]\ninput_ports: [in]")
            .unwrap();
    let input = graph.input("in").unwrap();
    graph.start().unwrap();
    drop(graph);
    assert_eq!(CLOSES.load(Ordering::SeqCst), 1);
    drop(input);
    assert_eq!(CLOSES.load(Ordering::SeqCst), 1);
}

#[test]
fn completed_output_remains_readable_after_graph_drop() {
    let graph = graph("DelegatingExecutor");
    let poller = graph.add_poller("out").unwrap();
    graph.start().unwrap();
    graph
        .input("in")
        .unwrap()
        .send(Packet::from_i64(42).at(Timestamp(0)))
        .unwrap();
    graph.close_all_inputs();
    graph.wait_done().unwrap();
    drop(graph);
    assert!(poller.next_result().unwrap().is_some());
    assert!(poller.next_result().unwrap().is_none());
}

static DROP_WORKER_ENTERED_TX: std::sync::OnceLock<std::sync::Mutex<Option<mpsc::Sender<()>>>> =
    std::sync::OnceLock::new();
static DROP_WORKER_RELEASE_RX: std::sync::OnceLock<std::sync::Mutex<Option<mpsc::Receiver<()>>>> =
    std::sync::OnceLock::new();
static DROP_WORKER_CLOSE_TX: std::sync::OnceLock<std::sync::Mutex<Option<mpsc::Sender<()>>>> =
    std::sync::OnceLock::new();

#[derive(Default)]
struct DropOnWorkerProbe;

impl Kernel for DropOnWorkerProbe {
    fn get_contract(c: &mut KernelContract) {
        c.input_any(0);
        c.output_any(0);
    }

    fn process(&mut self, ctx: &mut KernelCtx) -> lmflow::Result<()> {
        DROP_WORKER_ENTERED_TX
            .get()
            .unwrap()
            .lock()
            .unwrap()
            .as_ref()
            .unwrap()
            .send(())
            .map_err(|error| Error::Kernel(error.to_string()))?;
        DROP_WORKER_RELEASE_RX
            .get()
            .unwrap()
            .lock()
            .unwrap()
            .as_ref()
            .unwrap()
            .recv()
            .map_err(|error| Error::Kernel(error.to_string()))?;
        let packet = ctx.take_input(0);
        ctx.emit(0, packet)?;
        Ok(())
    }

    fn close(&mut self, _: &mut KernelCtx) -> lmflow::Result<()> {
        if let Some(tx) = DROP_WORKER_CLOSE_TX.get().unwrap().lock().unwrap().as_ref() {
            let _ = tx.send(());
        }
        Ok(())
    }
}

#[test]
fn dropping_last_graph_reference_on_worker_does_not_join_itself() {
    let (entered_tx, entered_rx) = mpsc::channel();
    let (release_tx, release_rx) = mpsc::channel();
    let (close_tx, close_rx) = mpsc::channel();
    *DROP_WORKER_ENTERED_TX
        .get_or_init(|| std::sync::Mutex::new(None))
        .lock()
        .unwrap() = Some(entered_tx);
    *DROP_WORKER_RELEASE_RX
        .get_or_init(|| std::sync::Mutex::new(None))
        .lock()
        .unwrap() = Some(release_rx);
    *DROP_WORKER_CLOSE_TX
        .get_or_init(|| std::sync::Mutex::new(None))
        .lock()
        .unwrap() = Some(close_tx);

    register_kernel::<DropOnWorkerProbe>("DropOnWorkerProbe").unwrap();
    let graph = common::graph_from_yaml(
        "executors: [{name: worker, type: ThreadPoolExecutor, num_threads: 1}]
nodes: [{kernel: DropOnWorkerProbe, executor: worker, input_ports: [in], output_ports: [out]}]
input_ports: [in]
output_ports: [out]",
    )
    .unwrap();
    graph.start().unwrap();
    graph
        .input("in")
        .unwrap()
        .send(Packet::from_i64(1).at(Timestamp(0)))
        .unwrap();

    // Hold Process on the worker so the external Graph handle can be dropped
    // while the worker's upgraded Arc is the final GraphInner reference.
    entered_rx
        .recv_timeout(Duration::from_secs(2))
        .expect("packet must reach the thread-pool worker");
    drop(graph);
    release_tx.send(()).unwrap();

    close_rx
        .recv_timeout(Duration::from_secs(2))
        .expect("GraphInner must finish destruction after the worker releases its Arc");
}
