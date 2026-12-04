//! Core-native execution for explicit linear `nodes[].block` programs.
//!
//! A Block is one Graph node. Its registered kernels share the outer invocation
//! and exchange packets in memory; no inner Graph edges, queues, schedulers, or
//! backpressure domains are created.

use std::cell::UnsafeCell;
use std::collections::{BTreeMap, BTreeSet};
use std::ffi::c_void;
use std::sync::Arc;

use crate::config::NodeConfig;
use crate::context::{Context, Options};
use crate::kernel::{Contract, KernelInstance, PortTable};
use crate::packet::Packet;
use crate::runtime::GraphShared;
use crate::status::{Error, Result};

pub(crate) struct BlockRuntime {
    state: UnsafeCell<BlockState>,
}

// SAFETY: the enclosing Graph Node has max_in_flight == 1, so its exclusive
// invocation token serializes every access to this state. Like KernelInstance,
// BlockRuntime never relies on a lock held across a user callback.
unsafe impl Send for BlockRuntime {}
unsafe impl Sync for BlockRuntime {}

struct BlockState {
    stages: Vec<BlockStage>,
}

struct BlockStage {
    kernel: KernelInstance,
    contract: Contract,
    context: Context,
}

impl BlockRuntime {
    pub(crate) fn compile(
        outer_name: &str,
        nodes: &[NodeConfig],
        outer_inputs: Arc<PortTable>,
        outer_outputs: Arc<PortTable>,
        shared: Arc<GraphShared>,
        origin: &str,
    ) -> Result<(Self, Contract)> {
        let mut stages: Vec<BlockStage> = Vec::with_capacity(nodes.len());
        for (index, node) in nodes.iter().enumerate() {
            let stage_origin = format!("{origin}.block[{index}]");
            let inputs = Arc::new(PortTable::build(
                &node.input_ports,
                &format!("{stage_origin}.input_ports"),
            )?);
            let outputs = Arc::new(PortTable::build(
                &node.output_ports,
                &format!("{stage_origin}.output_ports"),
            )?);
            let mut contract = Contract::new(inputs.clone(), outputs.clone());
            // SAFETY: contract remains alive and exclusively borrowed for the callback.
            unsafe {
                KernelInstance::fill_contract(
                    &node.kernel,
                    &mut contract as *mut Contract as *mut c_void,
                )
            }
            .map_err(|error| error.context(format!("{stage_origin}.kernel")))?;
            if let Some(error) = contract.take_error() {
                return Err(Error::InvalidArg(format!(
                    "{stage_origin}.kernel (kernel `{}`): GetContract failed: {error}",
                    node.kernel
                )));
            }
            crate::invocation::validate_contract(
                &format!("{stage_origin}.kernel (kernel `{}`)", node.kernel),
                &contract,
            )?;
            if let Some(previous) = stages.last() {
                check_type_compatibility(
                    &stage_origin,
                    previous.contract.output_types[0],
                    contract.input_types[0],
                )?;
            }
            let kernel = KernelInstance::create(&node.kernel)
                .map_err(|error| error.context(format!("{stage_origin}.kernel")))?;
            let stage_name = if node.name.is_empty() {
                format!("{outer_name}/block[{index}]")
            } else {
                format!("{outer_name}/{}", node.name)
            };
            let context = Context::new(
                stage_name,
                node.kernel.clone(),
                inputs,
                outputs,
                Arc::new(Options::new(node.options.clone())),
                Arc::new(BTreeMap::new()),
                shared.clone(),
            );
            stages.push(BlockStage {
                kernel,
                contract,
                context,
            });
        }

        let first = stages.first().expect("validated Block is non-empty");
        let last = stages.last().expect("validated Block is non-empty");
        let mut outer_contract = Contract::new(outer_inputs, outer_outputs);
        outer_contract.input_types[0] = first.contract.input_types[0];
        outer_contract.output_types[0] = last.contract.output_types[0];
        let mut required = BTreeSet::new();
        for stage in &stages {
            for name in &stage.contract.required_side_packets {
                if required.insert(name.clone()) {
                    outer_contract.required_side_packets.push(name.clone());
                }
            }
        }

        Ok((
            Self {
                state: UnsafeCell::new(BlockState { stages }),
            },
            outer_contract,
        ))
    }

    pub(crate) fn open(&self, outer: &mut Context) -> Result<()> {
        self.with_state(|state| {
            let mut opened = 0usize;
            let mut pending = Vec::new();
            for index in 0..state.stages.len() {
                let (callback_succeeded, result) = invoke_open(&mut state.stages[index], outer);
                if callback_succeeded {
                    // A successful Open callback creates a Close obligation even when
                    // its staged output subsequently fails contract validation.
                    opened += 1;
                }
                match result {
                    Ok(outputs) => pending.push((index + 1, outputs)),
                    Err(error) => {
                        close_opened_after_failure(&mut state.stages[..opened], outer);
                        return Err(error);
                    }
                }
            }
            for (start, packets) in pending {
                match process_from(&mut state.stages, start, packets, outer) {
                    Ok(outputs) => outer.staging[0].extend(outputs),
                    Err(error) => {
                        close_opened_after_failure(&mut state.stages[..opened], outer);
                        return Err(error);
                    }
                }
            }
            Ok(())
        })
    }

    pub(crate) fn process(&self, outer: &mut Context) -> Result<()> {
        self.with_state(|state| {
            let packet = outer.inputs[0].take().unwrap_or_default();
            let outputs = process_from(&mut state.stages, 0, vec![packet], outer)?;
            outer.staging[0].extend(outputs);
            Ok(())
        })
    }

    pub(crate) fn close(&self, outer: &mut Context) -> Result<()> {
        self.with_state(|state| {
            let mut first_error = None;
            for index in 0..state.stages.len() {
                match invoke_close(&mut state.stages[index], outer) {
                    Ok(packets) => {
                        match process_from(&mut state.stages, index + 1, packets, outer) {
                            Ok(outputs) => outer.staging[0].extend(outputs),
                            Err(error) if first_error.is_none() => first_error = Some(error),
                            Err(_) => {}
                        }
                    }
                    Err(error) if first_error.is_none() => first_error = Some(error),
                    Err(_) => {}
                }
            }
            first_error.map_or(Ok(()), Err)
        })
    }

    fn with_state<R>(&self, callback: impl FnOnce(&mut BlockState) -> R) -> R {
        // SAFETY: callers hold the enclosing node's exclusive invocation token;
        // config validation also rejects max_in_flight > 1 for Block nodes.
        unsafe { callback(&mut *self.state.get()) }
    }
}

fn check_type_compatibility(origin: &str, output: u64, input: u64) -> Result<()> {
    if output != 0 && input != 0 && output != input {
        return Err(Error::InvalidArg(format!(
            "{origin}: adjacent Block kernels have incompatible types: {} -> {}",
            crate::packet::type_name(output),
            crate::packet::type_name(input),
        )));
    }
    Ok(())
}

fn prepare(stage: &mut BlockStage, outer: &Context) {
    stage.context.reset();
    stage.context.side_packets = outer.side_packets.clone();
    stage.context.close_reason = outer.close_reason;
}

fn invoke_open(stage: &mut BlockStage, outer: &Context) -> (bool, Result<Vec<Packet>>) {
    prepare(stage, outer);
    // SAFETY: the enclosing node's invocation token exclusively owns this stage.
    let status = unsafe {
        stage
            .kernel
            .open(&mut stage.context as *mut Context as *mut c_void)
    };
    let result =
        crate::invocation::finish(&mut stage.context, &stage.contract.output_types, status)
            .map(|()| std::mem::take(&mut stage.context.staging[0]));
    (status == 0, result)
}

fn invoke_process(stage: &mut BlockStage, packet: Packet, outer: &Context) -> Result<Vec<Packet>> {
    prepare(stage, outer);
    stage.context.input_ts = packet.timestamp();
    stage.context.inputs[0] = Some(packet);
    let result = crate::invocation::check_inputs(&stage.context, &stage.contract.input_types)
        .and_then(|()| {
            // SAFETY: the enclosing node's invocation token exclusively owns this stage.
            let status = unsafe {
                stage
                    .kernel
                    .process(&mut stage.context as *mut Context as *mut c_void)
            };
            crate::invocation::finish(&mut stage.context, &stage.contract.output_types, status)
        });
    stage.context.clear_inputs();
    result?;
    Ok(std::mem::take(&mut stage.context.staging[0]))
}

fn invoke_close(stage: &mut BlockStage, outer: &Context) -> Result<Vec<Packet>> {
    prepare(stage, outer);
    // SAFETY: the enclosing node's invocation token exclusively owns this stage.
    let status = unsafe {
        stage
            .kernel
            .close(&mut stage.context as *mut Context as *mut c_void)
    };
    crate::invocation::finish(&mut stage.context, &stage.contract.output_types, status)?;
    Ok(std::mem::take(&mut stage.context.staging[0]))
}

fn process_from(
    stages: &mut [BlockStage],
    start: usize,
    mut packets: Vec<Packet>,
    outer: &Context,
) -> Result<Vec<Packet>> {
    for stage in &mut stages[start..] {
        let mut next = Vec::new();
        for packet in packets {
            next.extend(invoke_process(stage, packet, outer)?);
        }
        packets = next;
    }
    Ok(packets)
}

fn close_opened_after_failure(stages: &mut [BlockStage], outer: &Context) {
    for stage in stages.iter_mut().rev() {
        prepare(stage, outer);
        stage.context.close_reason = crate::runtime::CLOSE_ERROR;
        // Best-effort rollback: retain the originating Open/process error.
        let _ = unsafe {
            stage
                .kernel
                .close(&mut stage.context as *mut Context as *mut c_void)
        };
        stage.context.discard_staging();
    }
}
