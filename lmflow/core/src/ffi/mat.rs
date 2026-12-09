//! C ABI for Rust-native CPU matrices.

use std::sync::Arc;

use crate::mat::Mat;
use crate::packet::{Packet, PacketBody};
use crate::status::Error;
use crate::timestamp::Timestamp;

use super::*;

#[no_mangle]
pub unsafe extern "C" fn lmflow_mat_new(
    ndim: i32,
    shape: *const i64,
    dtype: i32,
) -> *mut LMFlowMat {
    guard_val(std::ptr::null_mut(), || {
        if !(2..=3).contains(&ndim) || shape.is_null() {
            last_error::set("lmflow_mat_new: ndim must be 2 or 3 and shape must be non-null");
            return std::ptr::null_mut();
        }
        let dims = std::slice::from_raw_parts(shape, ndim as usize);
        match Mat::zeros(dims, dtype) {
            Ok(mat) => Box::into_raw(Box::new(mat)) as *mut LMFlowMat,
            Err(error) => {
                last_error::set(&format!("lmflow_mat_new: {error}"));
                std::ptr::null_mut()
            }
        }
    })
}

#[no_mangle]
pub unsafe extern "C" fn lmflow_mat_from_packet(pkt: *mut LMFlowPacket) -> *mut LMFlowMat {
    guard_val(std::ptr::null_mut(), || {
        if pkt.is_null() {
            last_error::set("lmflow_mat_from_packet: pkt is null");
            return std::ptr::null_mut();
        }
        let source = &mut *pkt;
        if source.owner.is_null() {
            last_error::set(
                "lmflow_mat_from_packet: requires a caller-owned engine BUFFER packet (owner non-null)",
            );
            return std::ptr::null_mut();
        }

        // Reconstruct the caller's Arc, then validate through a clone. On failure the original
        // ownership is restored; on success the Mat keeps the clone and the caller's reference
        // is released.
        let arc = Arc::from_raw(source.owner as *const PacketBody);
        let timestamp = Timestamp(source.timestamp);
        let packet = Packet::from_arc(arc.clone(), timestamp);
        match Mat::from_packet_owned(packet) {
            Ok(mat) => {
                drop(arc);
                *source = LMFlowPacket::default();
                Box::into_raw(Box::new(mat)) as *mut LMFlowMat
            }
            Err(error) => {
                *source = own_packet(Packet::from_arc(arc, timestamp));
                last_error::set(&format!("lmflow_mat_from_packet: {error}"));
                std::ptr::null_mut()
            }
        }
    })
}

#[no_mangle]
pub unsafe extern "C" fn lmflow_mat_clone(mat: *const LMFlowMat) -> *mut LMFlowMat {
    guard_val(std::ptr::null_mut(), || {
        if mat.is_null() {
            last_error::set("lmflow_mat_clone: mat is null");
            return std::ptr::null_mut();
        }
        let value = &*(mat as *const Mat);
        Box::into_raw(Box::new(value.clone())) as *mut LMFlowMat
    })
}

#[no_mangle]
pub unsafe extern "C" fn lmflow_mat_free(mat: *mut LMFlowMat) {
    guard_val((), || {
        if !mat.is_null() {
            drop(Box::from_raw(mat as *mut Mat));
        }
    });
}

#[no_mangle]
pub unsafe extern "C" fn lmflow_mat_as_buffer(
    mat: *const LMFlowMat,
    out: *mut LMFlowBuffer,
) -> i32 {
    guard(|| {
        if mat.is_null() {
            return fail(Error::InvalidArg(
                "lmflow_mat_as_buffer: mat is null".into(),
            ));
        }
        if out.is_null() {
            return fail(Error::InvalidArg(
                "lmflow_mat_as_buffer: out is null".into(),
            ));
        }
        let value = &*(mat as *const Mat);
        match value.view() {
            Ok(view) => {
                fill_buffer_view(out, view.buffer_view());
                code::OK
            }
            Err(error) => fail(error),
        }
    })
}

#[no_mangle]
pub unsafe extern "C" fn lmflow_mat_make_mutable_buffer(
    mat: *mut LMFlowMat,
    out: *mut LMFlowBuffer,
) -> i32 {
    guard(|| {
        if mat.is_null() {
            return fail(Error::InvalidArg(
                "lmflow_mat_make_mutable_buffer: mat is null".into(),
            ));
        }
        if out.is_null() {
            return fail(Error::InvalidArg(
                "lmflow_mat_make_mutable_buffer: out is null".into(),
            ));
        }
        let value = &mut *(mat as *mut Mat);
        match value.view_mut() {
            Ok(view) => {
                fill_buffer_view(out, view.buffer_view());
                code::OK
            }
            Err(error) => fail(error),
        }
    })
}

#[no_mangle]
pub unsafe extern "C" fn lmflow_mat_to_packet(mat: *mut LMFlowMat) -> LMFlowPacket {
    guard_val(LMFlowPacket::default(), || {
        if mat.is_null() {
            last_error::set("lmflow_mat_to_packet: mat is null");
            return LMFlowPacket::default();
        }
        let value = *Box::from_raw(mat as *mut Mat);
        own_packet(value.into_packet())
    })
}
