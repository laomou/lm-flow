use lmflow::ffi::*;
use lmflow::status::code;
use lmflow::{register_kernel, Graph, Kernel, KernelCtx, Result};
use std::ffi::{c_void, CString};
use std::sync::Once;

#[derive(Default)]
struct Relay;
impl Kernel for Relay {
    fn process(&mut self, c: &mut KernelCtx) -> Result<()> {
        c.forward(0, 0)
    }
}
fn yaml() -> CString {
    static ONCE: Once = Once::new();
    ONCE.call_once(|| register_kernel::<Relay>("HostEntryRelay").unwrap());
    CString::new(
        "nodes:
  - {name: n, kernel: HostEntryRelay, input_ports: [in], output_ports: [out]}
input_ports: [in]
output_ports: [out]
",
    )
    .unwrap()
}
unsafe extern "C" fn observer(_: *mut c_void, _: LMFlowPacket) {}

#[test]
fn rust_and_c_observers_reject_registration_after_start() {
    let yaml = yaml();
    let graph = Graph::from_yaml(yaml.to_str().unwrap()).unwrap();
    graph.observe("out", |_| {}).unwrap();
    graph.observe_with_timestamp_bounds("out", |_| {}).unwrap();
    graph.start().unwrap();
    assert_eq!(
        graph.observe("out", |_| {}).unwrap_err().code(),
        code::STATE
    );
    assert_eq!(
        graph
            .observe_with_timestamp_bounds("out", |_| {})
            .unwrap_err()
            .code(),
        code::STATE
    );
    // The compatibility escape hatch must enforce the same rule.
    assert_eq!(
        graph
            .inner()
            .add_observer_fn("out", std::sync::Arc::new(|_| {}), false)
            .unwrap_err()
            .code(),
        code::STATE
    );
    graph.close_all_inputs();
    graph.wait_done().unwrap();
    unsafe {
        let graph = lmflow_graph_new();
        let out = CString::new("out").unwrap();
        assert_eq!(lmflow_graph_init_from_yaml(graph, yaml.as_ptr()), code::OK);
        for bounds in [false, true] {
            assert_eq!(
                lmflow_graph_observe_ex(
                    graph,
                    out.as_ptr(),
                    bounds,
                    Some(observer),
                    std::ptr::null_mut()
                ),
                code::OK
            );
        }
        assert_eq!(lmflow_graph_start(graph), code::OK);
        for bounds in [false, true] {
            assert_eq!(
                lmflow_graph_observe_ex(
                    graph,
                    out.as_ptr(),
                    bounds,
                    Some(observer),
                    std::ptr::null_mut()
                ),
                code::STATE
            );
        }
        lmflow_graph_close_all_inputs(graph);
        assert_eq!(lmflow_graph_wait_done_timeout(graph, 2000), code::OK);
        assert_eq!(
            lmflow_graph_observe(graph, out.as_ptr(), Some(observer), std::ptr::null_mut()),
            code::STATE
        );
        lmflow_graph_free(graph);
    }
}

#[test]
fn c_input_uses_shared_send_close_and_handle_lifetime_rules() {
    unsafe {
        let graph = lmflow_graph_new();
        let yaml = yaml();
        let input_name = CString::new("in").unwrap();
        let output_name = CString::new("out").unwrap();
        assert_eq!(lmflow_graph_init_from_yaml(graph, yaml.as_ptr()), code::OK);
        let input = lmflow_graph_input(graph, input_name.as_ptr());
        let output = lmflow_graph_add_poller(graph, output_name.as_ptr());
        assert!(!input.is_null() && !output.is_null());
        assert_eq!(lmflow_graph_start(graph), code::OK);
        assert_eq!(
            lmflow_input_send(input, lmflow_packet_from_i64(1, 0)),
            code::OK
        );
        assert_eq!(
            lmflow_input_try_send(input, lmflow_packet_from_i64(2, 1)),
            code::OK
        );
        assert_eq!(
            lmflow_graph_add_packet(graph, input_name.as_ptr(), lmflow_packet_from_i64(3, 2)),
            code::OK
        );
        lmflow_input_close(input);
        assert_eq!(lmflow_graph_wait_done_timeout(graph, 2000), code::OK);
        lmflow_graph_free(graph);
        for _ in 0..3 {
            let mut packet = LMFlowPacket::default();
            assert_eq!(lmflow_poller_next_status(output, &mut packet), code::OK);
            lmflow_packet_drop(&mut packet);
        }
        let mut packet = LMFlowPacket::default();
        assert_eq!(lmflow_poller_next_status(output, &mut packet), code::CLOSED);
        assert_ne!(
            lmflow_input_send(input, lmflow_packet_from_i64(4, 3)),
            code::OK
        );
        lmflow_input_close(input);
        lmflow_input_free(input);
        lmflow_poller_free(output);
    }
}
