mod common;

use std::mem::ManuallyDrop;
use std::sync::atomic::{AtomicBool, AtomicUsize, Ordering};
use std::sync::Arc;
use std::time::Duration;

use lmflow::{Graph, Packet, State, Timestamp};

fn graph(on_error: &str) -> Graph {
    common::graph_from_yaml(&format!(
        r#"
executors: [{{name: pool, type: ThreadPoolExecutor, num_threads: 2}}]
nodes:
  - name: pass
    kernel: PassThrough
    executor: pool
    input_ports: [in]
    output_ports: [out]
    on_error: {on_error}
input_ports: [in]
output_ports: [out]
"#
    ))
    .unwrap()
}

fn wait_for_observer_failure(graph: &mut ManuallyDrop<Graph>) {
    let result = graph.wait_done_timeout(Duration::from_secs(5));
    match result {
        Ok(()) => {
            // The regression this test guards against leaks scheduler state and
            // makes Graph::drop wait forever. Leak only on that failure path.
            unsafe { std::mem::forget(std::ptr::read(&**graph)) };
            panic!("observer panic must be reported through wait_done");
        }
        Err(error) => {
            if graph.state() != State::Terminated {
                unsafe { std::mem::forget(std::ptr::read(&**graph)) };
                panic!("graph did not terminate after observer panic: {error}");
            }
            assert!(
                error.to_string().contains("Rust observer panicked"),
                "unexpected error: {error}"
            );
        }
    }
}

#[test]
fn rust_observer_panic_releases_scheduler_state_and_allows_reset() {
    let mut graph = ManuallyDrop::new(graph("skip"));
    let calls = Arc::new(AtomicUsize::new(0));
    let observer_calls = calls.clone();
    graph
        .observe("out", move |_packet| {
            observer_calls.fetch_add(1, Ordering::SeqCst);
            panic!("observer boom");
        })
        .unwrap();

    graph.start().unwrap();
    graph
        .input("in")
        .unwrap()
        .send(Packet::from_i64(7).at(Timestamp(0)))
        .unwrap();
    graph.close_all_inputs();
    wait_for_observer_failure(&mut graph);
    assert_eq!(calls.load(Ordering::SeqCst), 1);

    graph.reset().unwrap();
    graph.start().unwrap();
    graph.close_all_inputs();
    let result = graph.wait_done_timeout(Duration::from_secs(5));
    if result.is_err() || graph.state() != State::Terminated {
        unsafe { std::mem::forget(std::ptr::read(&*graph)) };
        panic!("reset graph did not terminate cleanly: {result:?}");
    }
    unsafe { ManuallyDrop::drop(&mut graph) };
}

#[test]
fn timestamp_bound_observer_panic_releases_scheduler_state() {
    let mut graph = ManuallyDrop::new(graph("abort"));
    let calls = Arc::new(AtomicUsize::new(0));
    let observer_calls = calls.clone();
    let panic_once = Arc::new(AtomicBool::new(false));
    let observer_panic_once = panic_once.clone();
    graph
        .observe_with_timestamp_bounds("out", move |packet| {
            assert!(packet.is_empty());
            observer_calls.fetch_add(1, Ordering::SeqCst);
            if !observer_panic_once.swap(true, Ordering::SeqCst) {
                panic!("bound observer boom");
            }
        })
        .unwrap();

    graph.start().unwrap();
    graph.close_all_inputs();
    wait_for_observer_failure(&mut graph);
    assert_eq!(calls.load(Ordering::SeqCst), 1);

    graph.reset().unwrap();
    assert_eq!(graph.state(), State::Initialized);
    unsafe { ManuallyDrop::drop(&mut graph) };
}
