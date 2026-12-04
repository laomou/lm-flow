use lmflow::packet::type_id;
use lmflow::{
    register_kernel, Graph, Kernel, KernelContract, KernelCtx, KernelRunner, Packet, Result,
    Timestamp,
};
use std::sync::Once;
use std::time::Duration;

#[derive(Default)]
struct InvalidContract<const CASE: u8>;
impl<const CASE: u8> Kernel for InvalidContract<CASE> {
    fn get_contract(c: &mut KernelContract) {
        match CASE {
            0 => c.input_type(0, type_id::HOST_OBJECT),
            1 => c.output_type(0, type_id::HOST_OBJECT),
            2 => c.require_side_packet(""),
            _ => {
                c.require_side_packet("dup");
                c.require_side_packet("dup");
            }
        }
    }
    fn process(&mut self, _: &mut KernelCtx) -> Result<()> {
        Ok(())
    }
}
fn yaml(name: &str, options: &str) -> String {
    format!(
        "nodes:
  - {{name: n, kernel: {name}, input_ports: [in], output_ports: [out], options: {options}}}
input_ports: [in]
output_ports: [out]
"
    )
}
#[test]
fn graph_and_runner_reject_invalid_contracts_at_construction() {
    register_kernel::<InvalidContract<0>>("ParityBadInput").unwrap();
    register_kernel::<InvalidContract<1>>("ParityBadOutput").unwrap();
    register_kernel::<InvalidContract<2>>("ParityEmptySidePacket").unwrap();
    register_kernel::<InvalidContract<3>>("ParityDuplicateSidePacket").unwrap();
    for (name, diagnostic) in [
        ("ParityBadInput", "HOST_OBJECT"),
        ("ParityBadOutput", "HOST_OBJECT"),
        ("ParityEmptySidePacket", "empty"),
        ("ParityDuplicateSidePacket", "more than once"),
    ] {
        let graph_error = Graph::from_yaml(&yaml(name, "{}")).unwrap_err();
        let runner_error = KernelRunner::new(name, 1, 1)
            .err()
            .expect("runner accepted invalid contract");
        assert!(
            graph_error.to_string().contains(diagnostic),
            "{graph_error}"
        );
        assert!(
            runner_error.to_string().contains(diagnostic),
            "{runner_error}"
        );
    }
}
fn reserved_packet() -> Packet {
    unsafe extern "C" fn drop_payload(p: *mut std::ffi::c_void) {
        drop(unsafe { Box::from_raw(p as *mut i64) });
    }
    unsafe {
        Packet::from_foreign(
            Box::into_raw(Box::new(1i64)).cast(),
            type_id::HOST_OBJECT,
            Some(drop_payload),
        )
    }
}
#[derive(Default)]
struct Probe;
impl Probe {
    fn emit(c: &mut KernelCtx, phase: i64) -> Result<()> {
        if c.option_i64("phase", -1) == phase {
            c.emit(0, Packet::from_i64(1).at(Timestamp(0)))?;
            c.emit(0, reserved_packet().at(Timestamp(1)))?;
        }
        Ok(())
    }
}
impl Kernel for Probe {
    fn open(&mut self, c: &mut KernelCtx) -> Result<()> {
        Self::emit(c, 0)
    }
    fn process(&mut self, c: &mut KernelCtx) -> Result<()> {
        if c.option_i64("phase", -1) == -1 {
            c.forward(0, 0)
        } else {
            Self::emit(c, 1)
        }
    }
    fn close(&mut self, c: &mut KernelCtx) -> Result<()> {
        Self::emit(c, 2)
    }
}
fn register() {
    static ONCE: Once = Once::new();
    ONCE.call_once(|| register_kernel::<Probe>("ParityProbe").unwrap());
}
#[test]
fn any_input_rejects_reserved_payload_type_in_both_hosts() {
    register();
    let graph = Graph::from_yaml(&yaml("ParityProbe", "{}")).unwrap();
    let output = graph.add_poller("out").unwrap();
    graph.start().unwrap();
    graph
        .input("in")
        .unwrap()
        .send(reserved_packet().at(Timestamp(0)))
        .unwrap();
    graph.close_all_inputs();
    assert!(graph
        .wait_done_timeout(Duration::from_secs(2))
        .unwrap_err()
        .to_string()
        .contains("HOST_OBJECT"));
    assert!(output.try_next().is_none());
    let mut runner = KernelRunner::new("ParityProbe", 1, 1).unwrap();
    let error = runner
        .process(vec![Some(reserved_packet())], Timestamp(0))
        .unwrap_err();
    assert!(error.to_string().contains("HOST_OBJECT"), "{error}");
    assert!(runner.try_output(0).unwrap().is_none());
    runner
        .process(vec![Some(Packet::from_i64(2))], Timestamp(1))
        .unwrap();
    assert_eq!(runner.try_output(0).unwrap().unwrap().as_i64(), Some(2));
}
#[test]
fn any_output_rejects_reserved_payload_in_every_phase_without_partial_output() {
    register();
    for phase in 0..3 {
        let options = format!(r#"{{"phase": {phase}}}"#);
        let graph = Graph::from_yaml(&yaml("ParityProbe", &options)).unwrap();
        let output = graph.add_poller("out").unwrap();
        let error = if phase == 0 {
            graph.start().unwrap_err()
        } else {
            graph.start().unwrap();
            graph
                .input("in")
                .unwrap()
                .send(Packet::from_i64(0).at(Timestamp(0)))
                .unwrap();
            graph.close_all_inputs();
            graph.wait_done_timeout(Duration::from_secs(2)).unwrap_err()
        };
        assert!(error.to_string().contains("HOST_OBJECT"), "{error}");
        assert!(output.try_next().is_none());
        let mut runner = KernelRunner::new("ParityProbe", 1, 1).unwrap();
        runner.set_options_json(&options).unwrap();
        let error = match phase {
            0 => runner.open().unwrap_err(),
            1 => runner
                .process(vec![Some(Packet::from_i64(0))], Timestamp(0))
                .unwrap_err(),
            _ => {
                runner.open().unwrap();
                runner.close().unwrap_err()
            }
        };
        assert!(error.to_string().contains("HOST_OBJECT"), "{error}");
        assert!(runner.try_output(0).unwrap().is_none());
    }
}
