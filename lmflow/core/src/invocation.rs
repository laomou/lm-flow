//! Kernel contract and invocation validation shared by Graph and KernelRunner.
//!
//! Scheduling, input ownership and output delivery remain with each driver. In
//! particular Graph must propagate ingress statistics before releasing inputs.
//! Validation borrows existing buffers; failure discards staging without losing
//! its capacity, and successful output is not cloned or published here.

use crate::context::Context;
use crate::kernel::Contract;
use crate::status::{Error, Result};

pub(crate) fn validate_contract(origin: &str, contract: &Contract) -> Result<()> {
    for (which, types) in [
        ("input", &contract.input_types),
        ("output", &contract.output_types),
    ] {
        for (i, &type_id) in types.iter().enumerate() {
            crate::packet::validate_type_id(type_id).map_err(|error| {
                Error::InvalidArg(format!(
                    "{origin}: {which} port {i} declares an invalid type: \
                     {error}"
                ))
            })?;
        }
    }
    let mut required = std::collections::BTreeSet::new();
    for side_packet in &contract.required_side_packets {
        if side_packet.is_empty() {
            return Err(Error::InvalidArg(format!(
                "{origin}: GetContract declares an empty required side packet name"
            )));
        }
        if !required.insert(side_packet) {
            return Err(Error::InvalidArg(format!(
                "{origin}: GetContract declares required side packet `{side_packet}` more than once"
            )));
        }
    }
    Ok(())
}

pub(crate) fn check_inputs(ctx: &Context, types: &[u64]) -> Result<()> {
    for (port, &want) in types.iter().enumerate() {
        let is_batch = ctx
            .input_batches
            .get(port)
            .is_some_and(|batch| !batch.is_empty());
        for item in 0..ctx.input_count(port) {
            let Some(pkt) = ctx.input_at(port, item) else {
                continue;
            };
            if pkt.is_empty() {
                continue; // 空包(时间戳边界)不参与类型校验
            }
            let got = pkt.type_id();
            let location = || {
                if is_batch {
                    format!(" (batch item {item})")
                } else {
                    String::new()
                }
            };

            crate::packet::validate_type_id(got).map_err(|error| {
                Error::Kernel(format!(
                    "[{}] input port `{}`{} carries an invalid type: {error}",
                    ctx.node_name,
                    ctx.in_ports.name(port).unwrap_or("?"),
                    location(),
                ))
            })?;

            if want == 0 {
                continue; // 未声明类型 = 接受任意
            }
            if got != want {
                // `got == NONE` 是一个**有明确出路**的特例,但出路取决于包是谁造的 ——
                // 按 payload 形态分别给建议,否则会把 Rust API 推给 C/C++ 宿主(或反之)。
                // NONE 的来源不止一个:`Packet::new`(Native)、`from_foreign(.., 0, ..)`、
                // 以及 C ABI 侧 type_id 填 0 的自建包(Foreign)。
                let hint = if got == crate::packet::type_id::NONE {
                    match pkt.payload() {
                        Some(crate::packet::Payload::Foreign(_)) => {
                            " (the packet carries no declared type: its type_id is \
                             LMFLOW_TYPE_NONE, which means \"skip type checking\"; set a real \
                             LMFLOW_TYPE_* on the packet you submit, or declare this port as \
                             any-type)"
                        }
                        // Native = Rust 原生 payload,只可能来自 Rust 宿主
                        _ => {
                            " (the packet carries no declared type because its payload is \
                             Rust-native, e.g. built with `Packet::new`; use \
                             `Packet::from_i64` / `from_f64` / `from_builtin` for built-in \
                             payloads, implement `InteropType` and use `Packet::from_interop` \
                             for a custom type, or use unsafe `Packet::new_interop` only after \
                             manually proving the ABI layout)"
                        }
                    }
                } else {
                    ""
                };
                return Err(Error::Kernel(format!(
                    "[{}] input port `{}`{} type mismatch: contract declares {}, actual {}{}",
                    ctx.node_name,
                    ctx.in_ports.name(port).unwrap_or("?"),
                    location(),
                    crate::packet::type_name(want),
                    crate::packet::type_name(got),
                    hint,
                )));
            }
        }
    }
    Ok(())
}

fn check_outputs(ctx: &Context, types: &[u64]) -> Result<()> {
    for (port, packets) in ctx.staging.iter().enumerate() {
        let want = types[port];
        for pkt in packets {
            if pkt.is_empty() {
                continue;
            }
            let got = pkt.type_id();
            crate::packet::validate_type_id(got).map_err(|error| {
                Error::Kernel(format!(
                    "[{}] output port `{}` carries an invalid type: {error}",
                    ctx.node_name,
                    ctx.out_ports.name(port).unwrap_or("?"),
                ))
            })?;
            if want != crate::packet::type_id::NONE && got != want {
                return Err(Error::Kernel(format!(
                    "[{}] output port `{}` type mismatch: contract declares {}, actual {}",
                    ctx.node_name,
                    ctx.out_ports.name(port).unwrap_or("?"),
                    crate::packet::type_name(want),
                    crate::packet::type_name(got),
                )));
            }
        }
    }
    Ok(())
}

/// Complete callback validation before the driver publishes any output. A
/// callback failure takes precedence over invalid output and drops partial work.
/// The raw status remains available to track a successful Open's Close obligation.
pub(crate) fn finish(ctx: &mut Context, types: &[u64], status: i32) -> Result<()> {
    let result = if status != 0 {
        Err(ctx.take_error(status))
    } else {
        check_outputs(ctx, types)
    };
    if result.is_err() {
        ctx.discard_staging();
    }
    result
}
