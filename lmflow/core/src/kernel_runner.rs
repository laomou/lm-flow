//! Single-kernel test harness shared by Rust, C++ and Python hosts.
//!
//! Unlike [`crate::Graph`], this harness does not parse YAML or create an executor.
//! It drives one registered kernel directly through its contract and lifecycle.
//!
//! All lifecycle methods move output into the queue without retaining another
//! payload reference. Read Open, Process and Close output through `try_output`;
//! `process`, `process_pending` and `close` return only `Result<()>`.
//!
//! Contract validation and callback-output validation match Graph, including on
//! any-type ports. Missing side packets can be supplied before retrying Open;
//! callback and output-validation failures in Open remain sticky.
//!
//! ```no_run
//! use lmflow::{KernelRunner, Packet, Result, Timestamp};
//!
//! fn run_one(runner: &mut KernelRunner, input: Packet) -> Result<Vec<Packet>> {
//!     runner.process(vec![Some(input)], Timestamp(0))?;
//!     runner.close()?;
//!     let mut output = Vec::new();
//!     while let Some(packet) = runner.try_output(0)? {
//!         output.push(packet);
//!     }
//!     Ok(output)
//! }
//! ```

use std::collections::{BTreeMap, VecDeque};
use std::ffi::c_void;
use std::sync::Arc;

use crate::config::GraphConfig;
use crate::context::{Context, Options};
use crate::kernel::{Contract, KernelInstance, PortTable};
use crate::packet::Packet;
use crate::runtime::GraphShared;
use crate::status::{Error, Result};
use crate::timestamp::Timestamp;

pub struct KernelRunner {
    kernel: KernelInstance,
    contract: Contract,
    context: Context,
    opened: bool,
    open_error: Option<Error>,
    pending_inputs: Vec<Option<Packet>>,
    outputs: Vec<VecDeque<Packet>>,
}

impl KernelRunner {
    pub fn new(kernel_name: &str, input_ports: usize, output_ports: usize) -> Result<Self> {
        let inputs = Arc::new(PortTable::build(
            &(0..input_ports)
                .map(|i| format!("in{i}"))
                .collect::<Vec<_>>(),
            "kernel runner input_ports",
        )?);
        let outputs = Arc::new(PortTable::build(
            &(0..output_ports)
                .map(|i| format!("out{i}"))
                .collect::<Vec<_>>(),
            "kernel runner output_ports",
        )?);
        let mut contract = Contract::new(inputs.clone(), outputs.clone());
        unsafe {
            KernelInstance::fill_contract(
                kernel_name,
                &mut contract as *mut Contract as *mut c_void,
            )?;
        }
        if let Some(error) = contract.take_error() {
            return Err(Error::InvalidArg(format!(
                "kernel runner contract: {error}"
            )));
        }
        crate::invocation::validate_contract("kernel runner contract", &contract)?;
        let kernel = KernelInstance::create(kernel_name)?;
        let shared = Arc::new(GraphShared::new(GraphConfig::default()));
        let context = Context::new(
            "kernel_runner".into(),
            kernel_name.into(),
            inputs,
            outputs,
            Arc::new(Options::new(serde_yaml::Value::Mapping(
                serde_yaml::Mapping::new(),
            ))),
            Arc::new(BTreeMap::new()),
            shared,
        );
        Ok(Self {
            kernel,
            contract,
            context,
            opened: false,
            open_error: None,
            pending_inputs: (0..input_ports).map(|_| None).collect(),
            outputs: (0..output_ports).map(|_| VecDeque::new()).collect(),
        })
    }

    pub fn contract(&self) -> &Contract {
        &self.contract
    }

    pub fn set_options_json(&mut self, json: &str) -> Result<()> {
        if self.opened {
            return Err(Error::State(
                "kernel runner options must be set before open".into(),
            ));
        }
        let value: serde_yaml::Value = serde_json::from_str(json)
            .map_err(|error| Error::InvalidArg(format!("kernel runner options: {error}")))?;
        self.context.options = Arc::new(Options::new(value));
        Ok(())
    }

    pub fn set_side_packet(&mut self, name: &str, packet: Packet) -> Result<()> {
        if self.opened {
            return Err(Error::State(
                "kernel runner side packets must be set before open".into(),
            ));
        }
        Arc::make_mut(&mut self.context.side_packets).insert(name.into(), packet);
        Ok(())
    }

    pub fn open(&mut self) -> Result<()> {
        if let Some(error) = &self.open_error {
            return Err(error.clone());
        }
        if self.opened {
            return Ok(());
        }
        for name in &self.contract.required_side_packets {
            if !self.context.side_packets.contains_key(name) {
                return Err(Error::InvalidArg(format!(
                    "kernel runner missing required side packet `{name}`"
                )));
            }
        }
        self.context.reset();
        self.context.input_ts = Timestamp::unstarted();
        let status = unsafe { self.kernel.open(&mut self.context as *mut _ as *mut c_void) };
        // A successful callback still needs Close for cleanup if its outputs
        // fail validation. Keep that obligation separate from usable Open state.
        self.opened = status == 0;
        if let Err(error) =
            crate::invocation::finish(&mut self.context, &self.contract.output_types, status)
        {
            self.open_error = Some(error.clone());
            return Err(error);
        }
        self.enqueue_staging();
        Ok(())
    }

    /// Process inputs and move output into the queue without retaining a second
    /// packet reference. Read Open, Process and Close output via [Self::try_output].
    pub fn process(&mut self, inputs: Vec<Option<Packet>>, timestamp: Timestamp) -> Result<()> {
        self.open()?;
        if inputs.len() != self.context.inputs.len() {
            return Err(Error::InvalidArg(format!(
                "kernel runner expected {} inputs, got {}",
                self.context.inputs.len(),
                inputs.len()
            )));
        }
        self.context.reset();
        self.context.inputs = inputs
            .into_iter()
            .map(|packet| {
                packet.map(|packet| {
                    if packet.timestamp() == Timestamp::unset() {
                        packet.at(timestamp)
                    } else {
                        packet
                    }
                })
            })
            .collect();
        self.context.input_ts = timestamp;
        if let Err(error) =
            crate::invocation::check_inputs(&self.context, &self.contract.input_types)
        {
            self.context.clear_inputs();
            // Host-supplied inputs remain argument errors on the runner interface.
            return Err(match error {
                Error::Kernel(message) => Error::InvalidArg(message),
                other => other,
            });
        }
        let status = unsafe {
            self.kernel
                .process(&mut self.context as *mut _ as *mut c_void)
        };
        // Input borrows end with the callback, including error paths. Keeping
        // them here pins consumed payloads and forces CoW on forwarded output.
        self.context.clear_inputs();
        crate::invocation::finish(&mut self.context, &self.contract.output_types, status)?;
        self.enqueue_staging();
        Ok(())
    }

    pub fn add_input(&mut self, port: usize, packet: Packet) -> Result<()> {
        let slot = self
            .pending_inputs
            .get_mut(port)
            .ok_or_else(|| Error::InvalidArg(format!("input port index {port} is out of range")))?;
        if slot.is_some() {
            return Err(Error::State(format!(
                "kernel runner input port {port} already has a packet for the next process call"
            )));
        }
        *slot = Some(packet);
        Ok(())
    }

    /// Consume pending input slots and move output into the queue only.
    /// Pending inputs are released even when Open or Process fails.
    pub fn process_pending(&mut self, timestamp: Timestamp) -> Result<()> {
        let inputs = std::mem::take(&mut self.pending_inputs);
        let result = self.process(inputs, timestamp);
        self.pending_inputs = (0..self.context.inputs.len()).map(|_| None).collect();
        result
    }

    pub fn try_output(&mut self, port: usize) -> Result<Option<Packet>> {
        self.outputs
            .get_mut(port)
            .ok_or_else(|| Error::InvalidArg(format!("output port index {port} is out of range")))
            .map(VecDeque::pop_front)
    }

    /// Close with the same `Done` activation timestamp used by Graph, collecting
    /// any tail output carrying an explicit legal stream timestamp.
    /// Pending, unprocessed inputs are discarded; completed output remains readable.
    /// Tail output is moved into the queue and read via [Self::try_output].
    pub fn close(&mut self) -> Result<()> {
        // Discard inputs for an invocation that never ran, including before
        // Open and on Close errors. Preserve slots for the next session.
        self.pending_inputs.fill(None);
        if !self.opened {
            return Ok(());
        }
        self.context.reset();
        self.context.close_reason = if self.open_error.is_some() {
            crate::runtime::CLOSE_ERROR
        } else {
            crate::runtime::CLOSE_NORMAL
        };
        let status = unsafe {
            self.context.input_ts = Timestamp::done();
            self.kernel
                .close(&mut self.context as *mut _ as *mut c_void)
        };
        self.opened = false;
        if let Some(error) = &self.open_error {
            self.context.discard_staging();
            return Err(error.clone());
        }
        crate::invocation::finish(&mut self.context, &self.contract.output_types, status)?;
        self.enqueue_staging();
        Ok(())
    }

    fn enqueue_staging(&mut self) {
        for (output, staged) in self.outputs.iter_mut().zip(&mut self.context.staging) {
            output.extend(staged.drain(..));
        }
    }
}

impl Drop for KernelRunner {
    fn drop(&mut self) {
        let _ = self.close();
    }
}
