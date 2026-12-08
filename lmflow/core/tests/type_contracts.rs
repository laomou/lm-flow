//! 端口类型契约的两级校验:
//! * producer 与 consumer 都声明具体类型时,建图期即可证明不兼容并拒绝;
//! * 任一侧声明 ANY 时保留动态图能力,实际包在运行期校验;
//! * 算子必须兑现自己的输出契约,包括直接连图输出的路径。

use lmflow::packet::type_id;
use lmflow::{register_kernel, Graph, Kernel, KernelContract, KernelCtx, Packet, Timestamp};

#[derive(Default)]
struct I64Identity;
impl Kernel for I64Identity {
    fn get_contract(c: &mut KernelContract) {
        c.input_type(0, type_id::I64);
        c.output_type(0, type_id::I64);
    }

    fn process(&mut self, cc: &mut KernelCtx) -> lmflow::Result<()> {
        cc.forward(0, 0)
    }
}

#[derive(Default)]
struct F64Sink;
impl Kernel for F64Sink {
    fn get_contract(c: &mut KernelContract) {
        c.input_type(0, type_id::F64);
    }

    fn process(&mut self, _cc: &mut KernelCtx) -> lmflow::Result<()> {
        Ok(())
    }
}

#[derive(Default)]
struct I64BatchSum;
impl Kernel for I64BatchSum {
    fn get_contract(c: &mut KernelContract) {
        c.input_type(0, type_id::I64);
        c.output_type(0, type_id::I64);
    }

    fn process(&mut self, cc: &mut KernelCtx) -> lmflow::Result<()> {
        let mut sum = 0i64;
        for item in 0..cc.input_count(0) {
            sum += cc.input_at(0, item).and_then(Packet::as_i64).unwrap_or(0);
        }
        cc.emit(0, Packet::from_i64(sum))
    }
}

#[derive(Default)]
struct AnyIdentity;
impl Kernel for AnyIdentity {
    fn get_contract(c: &mut KernelContract) {
        c.input_any(0);
        c.output_any(0);
    }

    fn process(&mut self, cc: &mut KernelCtx) -> lmflow::Result<()> {
        cc.forward(0, 0)
    }
}

#[derive(Default)]
struct LiesAboutOutput;
impl Kernel for LiesAboutOutput {
    fn get_contract(c: &mut KernelContract) {
        c.input_any(0);
        c.output_type(0, type_id::I64);
    }

    fn process(&mut self, cc: &mut KernelCtx) -> lmflow::Result<()> {
        cc.emit(0, Packet::from_f64(1.5))
    }
}

#[derive(Default)]
struct ContractIndexOutOfRange;
impl Kernel for ContractIndexOutOfRange {
    fn get_contract(c: &mut KernelContract) {
        c.input_type(1, type_id::I64);
    }

    fn process(&mut self, _cc: &mut KernelCtx) -> lmflow::Result<()> {
        Ok(())
    }
}

#[derive(Default)]
struct ContractPanics;
impl Kernel for ContractPanics {
    fn get_contract(_c: &mut KernelContract) {
        panic!("contract panic marker");
    }

    fn process(&mut self, _cc: &mut KernelCtx) -> lmflow::Result<()> {
        Ok(())
    }
}

#[derive(Default)]
struct ContractUnknownType;
impl Kernel for ContractUnknownType {
    fn get_contract(c: &mut KernelContract) {
        c.input_type(0, 0xdead_beef);
    }

    fn process(&mut self, _cc: &mut KernelCtx) -> lmflow::Result<()> {
        Ok(())
    }
}

#[derive(Default)]
struct ContractDuplicateSidePacket;
impl Kernel for ContractDuplicateSidePacket {
    fn get_contract(c: &mut KernelContract) {
        c.require_side_packet("model");
        c.require_side_packet("model");
    }

    fn process(&mut self, _cc: &mut KernelCtx) -> lmflow::Result<()> {
        Ok(())
    }
}

fn register_test_kernels() {
    let _ = register_kernel::<I64Identity>("TypeTestI64Identity");
    let _ = register_kernel::<F64Sink>("TypeTestF64Sink");
    let _ = register_kernel::<I64BatchSum>("TypeTestI64BatchSum");
    let _ = register_kernel::<AnyIdentity>("TypeTestAnyIdentity");
    let _ = register_kernel::<LiesAboutOutput>("TypeTestLiesAboutOutput");
    let _ = register_kernel::<ContractIndexOutOfRange>("TypeTestContractIndexOutOfRange");
    let _ = register_kernel::<ContractPanics>("TypeTestContractPanics");
    let _ = register_kernel::<ContractUnknownType>("TypeTestContractUnknownType");
    let _ = register_kernel::<ContractDuplicateSidePacket>("TypeTestContractDuplicateSidePacket");
}

fn one_input_yaml(kernel: &str) -> String {
    format!(
        "nodes:\n  - {{ name: bad, kernel: {kernel}, input_ports: [in], output_ports: [] }}\ninput_ports: [in]\n"
    )
}

#[test]
fn get_contract_out_of_range_is_rejected() {
    register_test_kernels();
    let error = Graph::from_yaml(&one_input_yaml("TypeTestContractIndexOutOfRange")).unwrap_err();
    let message = error.to_string();
    assert!(message.contains("GetContract failed"), "{message}");
    assert!(message.contains("index 1 is out of range"), "{message}");
}

#[test]
fn get_contract_panic_is_rejected() {
    register_test_kernels();
    let error = Graph::from_yaml(&one_input_yaml("TypeTestContractPanics")).unwrap_err();
    let message = error.to_string();
    assert!(message.contains("GetContract failed"), "{message}");
    assert!(message.contains("contract panic marker"), "{message}");
}

#[test]
fn get_contract_unregistered_custom_type_is_rejected() {
    register_test_kernels();
    let error = Graph::from_yaml(&one_input_yaml("TypeTestContractUnknownType")).unwrap_err();
    let message = error.to_string();
    assert!(message.contains("unregistered custom type id"), "{message}");
}

#[test]
fn any_input_rejects_unregistered_custom_packet_at_runtime() {
    register_test_kernels();
    unsafe extern "C" fn drop_i64(pointer: *mut std::ffi::c_void) {
        drop(unsafe { Box::from_raw(pointer as *mut i64) });
    }
    let graph = Graph::from_yaml(
        r#"
nodes:
  - { name: dynamic, kernel: TypeTestAnyIdentity, input_ports: [in], output_ports: [out] }
input_ports: [in]
output_ports: [out]
"#,
    )
    .unwrap();
    graph.start().unwrap();
    let pointer = Box::into_raw(Box::new(7i64)) as *mut std::ffi::c_void;
    let packet =
        unsafe { Packet::from_foreign(pointer, 0xdead_beef, Some(drop_i64)) }.at(Timestamp(0));
    graph.input("in").unwrap().send(packet).unwrap();
    graph.close_all_inputs();

    let message = graph.wait_done().unwrap_err().to_string();
    assert!(message.contains("unregistered custom type id"), "{message}");
    assert!(
        message.contains("dynamic") && message.contains("in"),
        "{message}"
    );
}

#[test]
fn get_contract_duplicate_side_packet_is_rejected() {
    register_test_kernels();
    let error =
        Graph::from_yaml(&one_input_yaml("TypeTestContractDuplicateSidePacket")).unwrap_err();
    let message = error.to_string();
    assert!(message.contains("more than once"), "{message}");
}

#[test]
fn concrete_contract_mismatch_is_rejected_at_build() {
    register_test_kernels();
    let err = Graph::from_yaml(
        r#"
nodes:
  - { name: produce_i64, kernel: TypeTestI64Identity, input_ports: [in], output_ports: [mid] }
  - { name: consume_f64, kernel: TypeTestF64Sink, input_ports: [mid], output_ports: [] }
input_ports: [in]
"#,
    )
    .unwrap_err();
    let msg = err.to_string();
    assert!(
        msg.contains("edge `mid`")
            && msg.contains("produce_i64")
            && msg.contains("consume_f64")
            && msg.contains("I64")
            && msg.contains("F64"),
        "应在建图期给出完整连接诊断: {msg}"
    );
}

#[test]
fn matching_concrete_contracts_build_and_run() {
    register_test_kernels();
    let graph = Graph::from_yaml(
        r#"
nodes:
  - { name: first, kernel: TypeTestI64Identity, input_ports: [in], output_ports: [mid] }
  - { name: second, kernel: TypeTestI64Identity, input_ports: [mid], output_ports: [out] }
input_ports: [in]
output_ports: [out]
"#,
    )
    .unwrap();
    let poller = graph.add_poller("out").unwrap();
    graph.start().unwrap();
    graph
        .input("in")
        .unwrap()
        .send(Packet::from_i64(7).at(Timestamp(0)))
        .unwrap();
    graph.close_all_inputs();
    graph.wait_done().unwrap();
    assert_eq!(poller.next().and_then(|p| p.as_i64()), Some(7));
}

#[test]
fn typed_producer_to_any_consumer_is_allowed() {
    register_test_kernels();
    let graph = Graph::from_yaml(
        r#"
nodes:
  - { name: typed, kernel: TypeTestI64Identity, input_ports: [in], output_ports: [mid] }
  - { name: dynamic, kernel: TypeTestAnyIdentity, input_ports: [mid], output_ports: [out] }
input_ports: [in]
output_ports: [out]
"#,
    )
    .expect("typed → ANY 应静态兼容");
    let poller = graph.add_poller("out").unwrap();
    graph.start().unwrap();
    graph
        .input("in")
        .unwrap()
        .send(Packet::from_i64(8).at(Timestamp(0)))
        .unwrap();
    graph.close_all_inputs();
    graph.wait_done().unwrap();
    assert_eq!(poller.next().and_then(|p| p.as_i64()), Some(8));
}

#[test]
fn any_producer_to_typed_consumer_remains_runtime_checked() {
    register_test_kernels();
    let graph = Graph::from_yaml(
        r#"
nodes:
  - { name: dynamic, kernel: TypeTestAnyIdentity, input_ports: [in], output_ports: [mid] }
  - { name: consume_f64, kernel: TypeTestF64Sink, input_ports: [mid], output_ports: [] }
input_ports: [in]
"#,
    )
    .expect("ANY → typed 无法静态证明不兼容,应允许建图");
    graph.start().unwrap();
    graph
        .input("in")
        .unwrap()
        .send(Packet::from_i64(1).at(Timestamp(0)))
        .unwrap();
    graph.close_all_inputs();
    let msg = graph.wait_done().unwrap_err().to_string();
    assert!(
        msg.contains("input port `mid`") && msg.contains("I64") && msg.contains("F64"),
        "实际包仍应在 typed consumer 入口失败: {msg}"
    );
}

#[test]
fn batch_input_contract_checks_every_item_and_reports_index() {
    register_test_kernels();
    let graph = Graph::from_yaml(
        r#"
nodes:
  - name: batch
    kernel: TypeTestI64BatchSum
    input_ports: [in]
    output_ports: [out]
    input_policy: { type: batch, capacity: 2 }
input_ports: [in]
output_ports: [out]
"#,
    )
    .unwrap();
    graph.start().unwrap();
    let input = graph.input("in").unwrap();
    input.send(Packet::from_i64(3).at(Timestamp(0))).unwrap();
    input.send(Packet::from_f64(4.5).at(Timestamp(1))).unwrap();
    graph.close_all_inputs();

    let message = graph.wait_done().unwrap_err().to_string();
    assert!(
        message.contains("input port `in`")
            && message.contains("I64")
            && message.contains("F64")
            && message.contains("batch item 1"),
        "batch 内每个 item 都应校验,并指出失败下标: {message}"
    );
}

#[test]
fn matching_batch_input_contract_runs() {
    register_test_kernels();
    let graph = Graph::from_yaml(
        r#"
nodes:
  - name: batch
    kernel: TypeTestI64BatchSum
    input_ports: [in]
    output_ports: [out]
    input_policy: { type: batch, capacity: 2 }
input_ports: [in]
output_ports: [out]
"#,
    )
    .unwrap();
    let poller = graph.add_poller("out").unwrap();
    graph.start().unwrap();
    let input = graph.input("in").unwrap();
    input.send(Packet::from_i64(3).at(Timestamp(0))).unwrap();
    input.send(Packet::from_i64(4).at(Timestamp(1))).unwrap();
    graph.close_all_inputs();
    graph.wait_done().unwrap();
    assert_eq!(poller.next().and_then(|p| p.as_i64()), Some(7));
}

#[test]
fn kernel_output_must_satisfy_its_declared_contract() {
    register_test_kernels();
    let graph = Graph::from_yaml(
        r#"
nodes:
  - { name: liar, kernel: TypeTestLiesAboutOutput, input_ports: [in], output_ports: [out] }
input_ports: [in]
output_ports: [out]
"#,
    )
    .unwrap();
    let poller = graph.add_poller("out").unwrap();
    graph.start().unwrap();
    graph
        .input("in")
        .unwrap()
        .send(Packet::from_i64(1).at(Timestamp(0)))
        .unwrap();
    graph.close_all_inputs();
    let msg = graph.wait_done().unwrap_err().to_string();
    assert!(
        msg.contains("output port `out`") && msg.contains("I64") && msg.contains("F64"),
        "应指出算子违反自己的输出契约: {msg}"
    );
    assert!(
        poller.try_next().is_none(),
        "违反输出契约的包不得先到达图输出"
    );
}
