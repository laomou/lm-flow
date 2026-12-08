//! Rust core-native manual Block behavior through the public Graph seam.

use std::sync::{
    atomic::{AtomicUsize, Ordering},
    Arc, Once,
};

use lmflow::{register_kernel, Graph, Kernel, KernelContract, KernelCtx, Packet, Timestamp};

#[derive(Default)]
struct AddOption {
    scalar: i64,
}

impl Kernel for AddOption {
    fn get_contract(contract: &mut KernelContract) {
        contract.input_type(0, lmflow::packet::type_id::I64);
        contract.output_type(0, lmflow::packet::type_id::I64);
    }

    fn open(&mut self, context: &mut KernelCtx) -> lmflow::Result<()> {
        self.scalar = context.option_i64("scalar", 0);
        Ok(())
    }

    fn process(&mut self, context: &mut KernelCtx) -> lmflow::Result<()> {
        let input = context
            .input(0)
            .and_then(Packet::as_i64)
            .ok_or_else(|| context.fail("AddOption requires i64 input"))?;
        context.emit(0, Packet::from_i64(input + self.scalar))
    }
}

#[derive(Default)]
struct MultiplyOption {
    scalar: i64,
}

impl Kernel for MultiplyOption {
    fn get_contract(contract: &mut KernelContract) {
        contract.input_type(0, lmflow::packet::type_id::I64);
        contract.output_type(0, lmflow::packet::type_id::I64);
    }

    fn open(&mut self, context: &mut KernelCtx) -> lmflow::Result<()> {
        self.scalar = context.option_i64("scalar", 1);
        Ok(())
    }

    fn process(&mut self, context: &mut KernelCtx) -> lmflow::Result<()> {
        let input = context
            .input(0)
            .and_then(Packet::as_i64)
            .ok_or_else(|| context.fail("MultiplyOption requires i64 input"))?;
        context.emit(0, Packet::from_i64(input * self.scalar))
    }
}

#[derive(Default)]
struct F64Output;

impl Kernel for F64Output {
    fn get_contract(contract: &mut KernelContract) {
        contract.input_type(0, lmflow::packet::type_id::I64);
        contract.output_type(0, lmflow::packet::type_id::F64);
    }

    fn process(&mut self, context: &mut KernelCtx) -> lmflow::Result<()> {
        context.emit(0, Packet::from_f64(0.0))
    }
}

fn register_block_kernels() {
    static ONCE: Once = Once::new();
    ONCE.call_once(|| {
        register_kernel::<AddOption>("BlockAddOption").unwrap();
        register_kernel::<MultiplyOption>("BlockMultiplyOption").unwrap();
        register_kernel::<F64Output>("BlockF64Output").unwrap();
    });
}

#[test]
fn registered_rust_kernels_execute_inside_one_manual_block() {
    register_block_kernels();
    let graph = Graph::from_yaml(
        r#"
nodes:
  - name: arithmetic
    input_ports: [in]
    output_ports: [out]
    block:
      - name: add
        kernel: BlockAddOption
        input_ports: [in]
        output_ports: [tmp]
        options: { scalar: 1 }
      - name: multiply
        kernel: BlockMultiplyOption
        input_ports: [tmp]
        output_ports: [out]
        options: { scalar: 2 }
input_ports: [in]
output_ports: [out]
"#,
    )
    .expect("Rust core builds a Block from ordinary registered kernels");

    let output = graph.add_poller("out").unwrap();
    graph.start().unwrap();
    graph
        .input("in")
        .unwrap()
        .send(Packet::from_i64(3).at(Timestamp(17)))
        .unwrap();
    graph.close_all_inputs();
    graph.wait_done().unwrap();

    let packet = output.next().unwrap();
    assert_eq!(packet.as_i64(), Some(8));
    assert_eq!(packet.timestamp(), Timestamp(17));
    assert!(output.next().is_none());
}

#[derive(Default)]
struct LifecycleCounts {
    opens: [AtomicUsize; 2],
    processes: [AtomicUsize; 2],
    closes: [AtomicUsize; 2],
}

#[derive(Default)]
struct LifecycleProbe {
    counts: Option<Arc<LifecycleCounts>>,
    index: usize,
    delta: i64,
}

impl Kernel for LifecycleProbe {
    fn get_contract(contract: &mut KernelContract) {
        contract.input_type(0, lmflow::packet::type_id::I64);
        contract.output_type(0, lmflow::packet::type_id::I64);
        contract.require_side_packet("block_counts");
    }

    fn open(&mut self, context: &mut KernelCtx) -> lmflow::Result<()> {
        self.index = context.option_i64("index", 0) as usize;
        self.delta = context.option_i64("delta", 0);
        let counts = context
            .side_packet("block_counts")
            .and_then(|packet| packet.get::<Arc<LifecycleCounts>>())
            .cloned()
            .ok_or_else(|| context.fail("block_counts side packet has wrong type"))?;
        counts.opens[self.index].fetch_add(1, Ordering::SeqCst);
        self.counts = Some(counts);
        if context.option_bool("wrong_open_type", false) {
            context.emit(0, Packet::from_f64(1.0).at(Timestamp(-1)))?;
        }
        if context.option_bool("emit_open", false) {
            context.emit(0, Packet::from_i64(1).at(Timestamp(-1)))?;
        }
        if context.option_bool("fail_open", false) {
            return Err(context.fail("Block inner Open failed"));
        }
        Ok(())
    }

    fn process(&mut self, context: &mut KernelCtx) -> lmflow::Result<()> {
        self.counts.as_ref().unwrap().processes[self.index].fetch_add(1, Ordering::SeqCst);
        let value = context
            .input(0)
            .and_then(Packet::as_i64)
            .ok_or_else(|| context.fail("LifecycleProbe requires i64 input"))?;
        context.emit(0, Packet::from_i64(value + self.delta))
    }

    fn close(&mut self, context: &mut KernelCtx) -> lmflow::Result<()> {
        self.counts.as_ref().unwrap().closes[self.index].fetch_add(1, Ordering::SeqCst);
        if context.option_bool("emit_close", false) {
            context.emit(
                0,
                Packet::from_i64(context.option_i64("close_value", 0))
                    .at(Timestamp(context.option_i64("close_timestamp", 100))),
            )?;
        }
        Ok(())
    }
}

fn register_lifecycle_probe() {
    static ONCE: Once = Once::new();
    ONCE.call_once(|| register_kernel::<LifecycleProbe>("BlockLifecycleProbe").unwrap());
}

fn lifecycle_graph(second_options: &str) -> Graph {
    Graph::from_yaml(&format!(
        r#"
nodes:
  - name: lifecycle
    input_ports: [in]
    output_ports: [out]
    block:
      - name: first
        kernel: BlockLifecycleProbe
        input_ports: [in]
        output_ports: [tmp]
        options: {{ index: 0, delta: 1, emit_open: true, emit_close: true, close_value: 10, close_timestamp: 100 }}
      - name: second
        kernel: BlockLifecycleProbe
        input_ports: [tmp]
        output_ports: [out]
        options: {{ index: 1, delta: 1, emit_close: true, close_value: 20, close_timestamp: 101, {second_options} }}
input_ports: [in]
output_ports: [out]
"#
    ))
    .unwrap()
}

#[test]
fn block_shares_side_packets_and_pipelines_open_process_and_close_outputs() {
    register_lifecycle_probe();
    let counts = Arc::new(LifecycleCounts::default());
    let graph = lifecycle_graph("");
    graph
        .set_side_packet("block_counts", Packet::new(counts.clone()))
        .unwrap();
    let output = graph.add_poller("out").unwrap();
    graph.start().unwrap();
    graph
        .input("in")
        .unwrap()
        .send(Packet::from_i64(3).at(Timestamp(17)))
        .unwrap();
    graph.close_all_inputs();
    graph.wait_done().unwrap();

    let mut values = Vec::new();
    while let Some(packet) = output.next() {
        values.push(packet.as_i64().unwrap());
    }
    assert_eq!(values, vec![2, 5, 11, 20]);
    assert_eq!(counts.opens[0].load(Ordering::SeqCst), 1);
    assert_eq!(counts.opens[1].load(Ordering::SeqCst), 1);
    assert_eq!(counts.processes[0].load(Ordering::SeqCst), 1);
    assert_eq!(counts.processes[1].load(Ordering::SeqCst), 3);
    assert_eq!(counts.closes[0].load(Ordering::SeqCst), 1);
    assert_eq!(counts.closes[1].load(Ordering::SeqCst), 1);
}

#[test]
fn failed_inner_open_rolls_back_only_previously_opened_stages() {
    register_lifecycle_probe();
    let counts = Arc::new(LifecycleCounts::default());
    let graph = lifecycle_graph("fail_open: true");
    graph
        .set_side_packet("block_counts", Packet::new(counts.clone()))
        .unwrap();
    let error = graph.start().unwrap_err().to_string();
    assert!(error.contains("Block inner Open failed"), "{error}");
    drop(graph);

    assert_eq!(counts.opens[0].load(Ordering::SeqCst), 1);
    assert_eq!(counts.opens[1].load(Ordering::SeqCst), 1);
    assert_eq!(counts.closes[0].load(Ordering::SeqCst), 1);
    assert_eq!(counts.closes[1].load(Ordering::SeqCst), 0);
}

#[test]
fn successful_inner_open_is_closed_when_its_output_fails_validation() {
    register_lifecycle_probe();
    let counts = Arc::new(LifecycleCounts::default());
    let graph = lifecycle_graph("wrong_open_type: true");
    graph
        .set_side_packet("block_counts", Packet::new(counts.clone()))
        .unwrap();
    let error = graph.start().unwrap_err().to_string();
    assert!(error.contains("type mismatch"), "{error}");
    drop(graph);

    assert_eq!(counts.opens[0].load(Ordering::SeqCst), 1);
    assert_eq!(counts.opens[1].load(Ordering::SeqCst), 1);
    assert_eq!(counts.closes[0].load(Ordering::SeqCst), 1);
    assert_eq!(counts.closes[1].load(Ordering::SeqCst), 1);
}

#[test]
fn incompatible_adjacent_kernel_contracts_fail_when_the_graph_is_built() {
    register_block_kernels();
    let result = Graph::from_yaml(
        r#"
input_ports: [in]
output_ports: [out]
nodes:
  - input_ports: [in]
    output_ports: [out]
    block:
      - kernel: BlockF64Output
        input_ports: [in]
        output_ports: [tmp]
      - kernel: BlockMultiplyOption
        input_ports: [tmp]
        output_ports: [out]
"#,
    );
    let error = match result {
        Ok(_) => panic!("incompatible adjacent contracts must not build"),
        Err(error) => error,
    };
    assert_eq!(error.code(), lmflow::status::code::INVALID_ARG);
    assert!(error.to_string().contains("incompatible types"), "{error}");
}

#[test]
fn block_local_ports_are_remapped_when_its_node_is_inside_a_subgraph() {
    register_block_kernels();
    let graph = Graph::from_yaml(
        r#"
subgraphs:
  Arithmetic:
    input_ports: [sin]
    output_ports: [sout]
    nodes:
      - input_ports: [sin]
        output_ports: [sout]
        block:
          - kernel: BlockAddOption
            input_ports: [sin]
            output_ports: [tmp]
            options: { scalar: 1 }
          - kernel: BlockMultiplyOption
            input_ports: [tmp]
            output_ports: [sout]
            options: { scalar: 2 }
nodes:
  - name: arithmetic
    type: Arithmetic
    input_ports: [in]
    output_ports: [out]
input_ports: [in]
output_ports: [out]
"#,
    )
    .unwrap();

    let output = graph.add_poller("out").unwrap();
    graph.start().unwrap();
    graph
        .input("in")
        .unwrap()
        .send(Packet::from_i64(3).at(Timestamp(23)))
        .unwrap();
    graph.close_all_inputs();
    graph.wait_done().unwrap();

    let packet = output.next().unwrap();
    assert_eq!(packet.as_i64(), Some(8));
    assert_eq!(packet.timestamp(), Timestamp(23));
    assert!(output.next().is_none());
}
