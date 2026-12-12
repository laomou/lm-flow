//! Rust-native CPU matrices built on the existing BUFFER packet payload.
//!
//! Mat owns a Packet whose payload is an N-dimensional BufferData. It does not introduce a new
//! packet type: Graph edges, kernels, polling, timestamps, metadata, and copy-on-write keep their
//! existing semantics. Views borrow the mat and never outlive it.

use std::ffi::c_void;
use std::marker::PhantomData;
use std::mem::{align_of, size_of};
use std::ptr;

use crate::packet::{self, BufferData, BufferView, Builtin, Packet, MAX_DIMS};
use crate::status::{Error, Result};

/// A rectangular region of interest in the first two axes of a Mat.
///
/// The channel axis of an HWC mat is always selected in full. Coordinates and extents are measured
/// in pixels, not bytes.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Roi {
    pub x: i64,
    pub y: i64,
    pub width: i64,
    pub height: i64,
}

/// A primitive numeric element type that can be viewed as a Mat slice.
///
/// # Safety
///
/// Implementors must be the exact primitive type named by Self::DTYPE, with the same size and
/// alignment as packet::dtype_size and packet::dtype_alignment. Every bit pattern of the
/// implementor must be valid.
pub unsafe trait MatElement: Copy {
    const DTYPE: i32;
}

macro_rules! impl_mat_element {
    ($ty:ty, $dtype:expr) => {
        // SAFETY: the primitive has the layout and validity required by the dtype.
        unsafe impl MatElement for $ty {
            const DTYPE: i32 = $dtype;
        }
    };
}

impl_mat_element!(u8, packet::dtype::U8);
impl_mat_element!(i8, packet::dtype::I8);
impl_mat_element!(u16, packet::dtype::U16);
impl_mat_element!(i16, packet::dtype::I16);
impl_mat_element!(i32, packet::dtype::I32);
impl_mat_element!(i64, packet::dtype::I64);
impl_mat_element!(f32, packet::dtype::F32);
impl_mat_element!(f64, packet::dtype::F64);

/// A CPU 2D [H, W] or HWC [H, W, C] matrix backed by a BUFFER packet.
///
/// Cloning is cheap and shares the payload. Calling a mutable accessor performs copy-on-write when
/// the payload is shared, so clones never observe each other's writes.
#[derive(Clone, Debug)]
pub struct Mat {
    packet: Packet,
    shape: [i64; MAX_DIMS],
    strides: [i64; MAX_DIMS],
    ndim: usize,
    dtype: i32,
}

/// An immutable borrowed view of a Mat or one of its regions.
#[derive(Clone, Copy)]
pub struct MatView<'a> {
    view: BufferView,
    marker: PhantomData<&'a Mat>,
}

/// A mutable borrowed view of a Mat or one of its regions.
pub struct MatViewMut<'a> {
    view: BufferView,
    marker: PhantomData<&'a mut Mat>,
}

impl Mat {
    /// Allocate a zero-filled contiguous matrix.
    pub fn zeros(shape: &[i64], dtype: i32) -> Result<Self> {
        Self::from_buffer(BufferData::new(shape, dtype)?)
    }

    /// Create a contiguous matrix from exactly shape.product() * dtype_size(dtype) bytes.
    pub fn from_vec(shape: &[i64], dtype: i32, bytes: Vec<u8>) -> Result<Self> {
        let (_, _, expected) = BufferData::checked_layout(shape, dtype)?;
        if expected != bytes.len() {
            return Err(Error::InvalidArg(format!(
                "Mat byte length mismatch: expected {expected} bytes for shape {shape:?} and dtype {dtype}, got {}",
                bytes.len()
            )));
        }
        let mut buffer = BufferData::new(shape, dtype)?;
        buffer.bytes.copy_from_slice(&bytes);
        Self::from_buffer(buffer)
    }

    /// Adopt an owned buffer after validating its 2D/HWC layout.
    pub fn from_buffer(buffer: BufferData) -> Result<Self> {
        let ndim = checked_ndim(buffer.ndim)?;
        let shape = buffer.shape;
        let strides = buffer.strides;
        let dtype = buffer.dtype;
        validate_layout(
            &shape[..ndim],
            &strides[..ndim],
            dtype,
            buffer.bytes.as_ptr() as *mut c_void,
            Some(buffer.bytes.len()),
        )?;
        Ok(Self {
            packet: Packet::from_builtin(Builtin::Buffer(buffer)),
            shape,
            strides,
            ndim,
            dtype,
        })
    }

    /// Clone an existing BUFFER packet without copying its payload.
    pub fn from_packet(packet: &Packet) -> Result<Self> {
        Self::from_packet_owned(packet.clone())
    }

    pub(crate) fn from_packet_owned(packet: Packet) -> Result<Self> {
        if packet.type_id() != packet::type_id::BUFFER {
            return Err(Error::InvalidArg(format!(
                "Mat requires a BUFFER packet, got type id {}",
                packet.type_id()
            )));
        }
        let view = packet
            .buffer_view()
            .ok_or_else(|| Error::InvalidArg("BUFFER packet has no buffer view".into()))?;
        let ndim = checked_ndim(view.ndim)?;
        let storage_len = packet_storage_len(&packet);
        validate_layout(
            &view.shape[..ndim],
            &view.strides[..ndim],
            view.dtype,
            view.data,
            storage_len,
        )?;
        Ok(Self {
            packet,
            shape: view.shape,
            strides: view.strides,
            ndim,
            dtype: view.dtype,
        })
    }

    /// Clone the underlying packet, preserving its timestamp and metadata.
    pub fn to_packet(&self) -> Packet {
        self.packet.clone()
    }

    /// Consume this mat and return its underlying packet.
    pub fn into_packet(self) -> Packet {
        self.packet
    }

    /// Return a contiguous owned copy of the current matrix contents.
    pub fn to_buffer(&self) -> Result<BufferData> {
        let view = self
            .packet
            .buffer_view()
            .ok_or_else(|| Error::InvalidArg("Mat packet does not expose a buffer view".into()))?;
        copy_view_to_contiguous(&view)
    }

    pub fn shape(&self) -> &[i64] {
        &self.shape[..self.ndim]
    }

    pub fn strides(&self) -> &[i64] {
        &self.strides[..self.ndim]
    }

    pub fn ndim(&self) -> usize {
        self.ndim
    }

    pub fn dtype(&self) -> i32 {
        self.dtype
    }

    pub fn rows(&self) -> i64 {
        self.shape[0]
    }

    pub fn cols(&self) -> i64 {
        self.shape[1]
    }

    pub fn channels(&self) -> i64 {
        if self.ndim == 3 {
            self.shape[2]
        } else {
            1
        }
    }

    pub fn is_contiguous(&self) -> bool {
        layout_is_contiguous(self.shape(), self.strides(), self.dtype)
            .expect("Mat layout was validated at construction")
    }

    /// Borrow the full matrix read-only.
    pub fn view(&self) -> Result<MatView<'_>> {
        let view = self
            .packet
            .buffer_view()
            .ok_or_else(|| Error::InvalidArg("Mat packet does not expose a buffer view".into()))?;
        validate_layout(
            &view.shape[..view.ndim as usize],
            &view.strides[..view.ndim as usize],
            view.dtype,
            view.data,
            packet_storage_len(&self.packet),
        )?;
        Ok(MatView {
            view,
            marker: PhantomData,
        })
    }

    /// Borrow the full matrix mutably, copying first when the payload is shared.
    pub fn view_mut(&mut self) -> Result<MatViewMut<'_>> {
        let view = self.packet.make_mutable_buffer()?;
        self.strides = view.strides;
        validate_layout(
            &view.shape[..view.ndim as usize],
            &view.strides[..view.ndim as usize],
            view.dtype,
            view.data,
            packet_storage_len(&self.packet),
        )?;
        Ok(MatViewMut {
            view,
            marker: PhantomData,
        })
    }

    /// Borrow a rectangular region without copying.
    pub fn roi(&self, roi: Roi) -> Result<MatView<'_>> {
        let mut view = self.view()?.view;
        adjust_roi(&mut view, roi)?;
        Ok(MatView {
            view,
            marker: PhantomData,
        })
    }

    /// Borrow a rectangular region mutably, copying first when the payload is shared.
    pub fn roi_mut(&mut self, roi: Roi) -> Result<MatViewMut<'_>> {
        let mut view = self.view_mut()?.view;
        adjust_roi(&mut view, roi)?;
        Ok(MatViewMut {
            view,
            marker: PhantomData,
        })
    }

    /// Access a contiguous matrix as a typed slice.
    pub fn as_slice<T: MatElement>(&self) -> Result<&[T]> {
        let view = self
            .packet
            .buffer_view()
            .ok_or_else(|| Error::InvalidArg("Mat packet does not expose a buffer view".into()))?;
        validate_layout(
            &view.shape[..view.ndim as usize],
            &view.strides[..view.ndim as usize],
            view.dtype,
            view.data,
            packet_storage_len(&self.packet),
        )?;
        let count = validate_typed_slice::<T>(&view)?;
        if count == 0 {
            return Ok(&[]);
        }
        // SAFETY: the view borrows this Mat's packet for the duration of &self, and validation
        // proves the contiguous range and element type are valid.
        Ok(unsafe { std::slice::from_raw_parts(view.data as *const T, count) })
    }

    /// Access a contiguous matrix as a typed mutable slice, performing copy-on-write if needed.
    pub fn as_mut_slice<T: MatElement>(&mut self) -> Result<&mut [T]> {
        let view = self.packet.make_mutable_buffer()?;
        self.strides = view.strides;
        validate_layout(
            &view.shape[..view.ndim as usize],
            &view.strides[..view.ndim as usize],
            view.dtype,
            view.data,
            packet_storage_len(&self.packet),
        )?;
        let count = validate_typed_slice::<T>(&view)?;
        if count == 0 {
            return Ok(&mut []);
        }
        // SAFETY: make_mutable_buffer guarantees unique writable access for the duration of
        // &mut self, and validation proves the contiguous range and element type are valid.
        Ok(unsafe { std::slice::from_raw_parts_mut(view.data as *mut T, count) })
    }
}

impl<'a> MatView<'a> {
    pub(crate) fn buffer_view(&self) -> BufferView {
        self.view
    }

    pub fn data(&self) -> *const c_void {
        self.view.data
    }

    pub fn shape(&self) -> &[i64] {
        &self.view.shape[..self.view.ndim as usize]
    }

    pub fn strides(&self) -> &[i64] {
        &self.view.strides[..self.view.ndim as usize]
    }

    pub fn ndim(&self) -> usize {
        self.view.ndim as usize
    }

    pub fn dtype(&self) -> i32 {
        self.view.dtype
    }

    pub fn rows(&self) -> i64 {
        self.shape()[0]
    }

    pub fn cols(&self) -> i64 {
        self.shape()[1]
    }

    pub fn channels(&self) -> i64 {
        if self.ndim() == 3 {
            self.shape()[2]
        } else {
            1
        }
    }

    pub fn is_contiguous(&self) -> bool {
        layout_is_contiguous(self.shape(), self.strides(), self.dtype())
            .expect("MatView layout was validated before construction")
    }

    pub fn as_slice<T: MatElement>(&self) -> Result<&[T]> {
        typed_slice_from_view::<T>(&self.view)
    }
}

impl<'a> MatViewMut<'a> {
    pub(crate) fn buffer_view(&self) -> BufferView {
        self.view
    }

    pub fn data(&self) -> *mut c_void {
        self.view.data
    }

    pub fn shape(&self) -> &[i64] {
        &self.view.shape[..self.view.ndim as usize]
    }

    pub fn strides(&self) -> &[i64] {
        &self.view.strides[..self.view.ndim as usize]
    }

    pub fn ndim(&self) -> usize {
        self.view.ndim as usize
    }

    pub fn dtype(&self) -> i32 {
        self.view.dtype
    }

    pub fn rows(&self) -> i64 {
        self.shape()[0]
    }

    pub fn cols(&self) -> i64 {
        self.shape()[1]
    }

    pub fn channels(&self) -> i64 {
        if self.ndim() == 3 {
            self.shape()[2]
        } else {
            1
        }
    }

    pub fn is_contiguous(&self) -> bool {
        layout_is_contiguous(self.shape(), self.strides(), self.dtype())
            .expect("MatViewMut layout was validated before construction")
    }

    pub fn as_mut_slice<T: MatElement>(&mut self) -> Result<&mut [T]> {
        typed_mut_slice_from_view::<T>(&mut self.view)
    }
}

fn checked_ndim(ndim: i32) -> Result<usize> {
    let ndim = usize::try_from(ndim)
        .map_err(|_| Error::InvalidArg(format!("Mat ndim must not be negative, got {ndim}")))?;
    if ndim > MAX_DIMS {
        return Err(Error::InvalidArg(format!(
            "Mat ndim exceeds the maximum of {MAX_DIMS}, got {ndim}"
        )));
    }
    Ok(ndim)
}

fn packet_storage_len(packet: &Packet) -> Option<usize> {
    match packet.as_builtin() {
        Some(Builtin::Buffer(buffer)) => Some(buffer.bytes.len()),
        _ => None,
    }
}

fn validate_layout(
    shape: &[i64],
    strides: &[i64],
    dtype: i32,
    data: *mut c_void,
    storage_len: Option<usize>,
) -> Result<()> {
    if shape.len() != strides.len() || (shape.len() != 2 && shape.len() != 3) {
        return Err(Error::InvalidArg(format!(
            "Mat supports only 2D [H, W] or HWC [H, W, C] layouts, got {} dimensions",
            shape.len()
        )));
    }
    let element_size = packet::dtype_size(dtype);
    let alignment = packet::dtype_alignment(dtype);
    if element_size == 0 || alignment == 0 {
        return Err(Error::InvalidArg(format!("unknown Mat dtype {dtype}")));
    }

    let mut element_count = 1usize;
    let mut max_offset = 0i128;
    for (axis, (&dim, &stride)) in shape.iter().zip(strides).enumerate() {
        if dim < 0 {
            return Err(Error::InvalidArg(format!(
                "Mat shape[{axis}] must not be negative, got {dim}"
            )));
        }
        let dim = usize::try_from(dim)
            .map_err(|_| Error::InvalidArg(format!("Mat shape[{axis}] is too large")))?;
        element_count = element_count
            .checked_mul(dim)
            .ok_or_else(|| Error::InvalidArg("Mat element count overflow".into()))?;
        if stride < 0 || (dim > 1 && stride == 0) {
            return Err(Error::InvalidArg(format!(
                "Mat stride[{axis}] must be positive for non-singleton axes, got {stride}"
            )));
        }
        if !(stride as u128).is_multiple_of(alignment as u128) {
            return Err(Error::InvalidArg(format!(
                "Mat stride[{axis}] {stride} is not aligned for dtype {dtype}"
            )));
        }
        let extent = (dim.saturating_sub(1) as i128)
            .checked_mul(i128::from(stride))
            .ok_or_else(|| Error::InvalidArg("Mat stride extent overflow".into()))?;
        max_offset = max_offset
            .checked_add(extent)
            .ok_or_else(|| Error::InvalidArg("Mat maximum offset overflow".into()))?;
    }
    let required_bytes = max_offset
        .checked_add(element_size as i128)
        .ok_or_else(|| Error::InvalidArg("Mat byte extent overflow".into()))?;
    if required_bytes > isize::MAX as i128 {
        return Err(Error::InvalidArg(
            "Mat byte extent exceeds platform pointer offsets".into(),
        ));
    }
    if element_count > 0 {
        if data.is_null() {
            return Err(Error::InvalidArg(
                "Mat data must be non-null for a non-empty shape".into(),
            ));
        }
        if !(data as usize).is_multiple_of(alignment) {
            return Err(Error::InvalidArg(format!(
                "Mat data pointer is not aligned for dtype {dtype}"
            )));
        }
        let end = (data as usize as i128)
            .checked_add(required_bytes)
            .ok_or_else(|| Error::InvalidArg("Mat end address overflow".into()))?;
        if end > usize::MAX as i128 {
            return Err(Error::InvalidArg(
                "Mat address range exceeds the platform address space".into(),
            ));
        }
    }
    if let Some(storage_len) = storage_len {
        if element_count > 0 && required_bytes > storage_len as i128 {
            return Err(Error::InvalidArg(format!(
                "Mat layout requires {required_bytes} bytes but storage has {storage_len}"
            )));
        }
    }
    Ok(())
}

fn layout_is_contiguous(shape: &[i64], strides: &[i64], dtype: i32) -> Result<bool> {
    let (_, expected, _) = BufferData::checked_layout(shape, dtype)?;
    if shape.contains(&0) {
        return Ok(true);
    }
    for axis in 0..shape.len() {
        if shape[axis] > 1 && strides[axis] != expected[axis] {
            return Ok(false);
        }
    }
    Ok(true)
}

fn validate_typed_slice<T: MatElement>(view: &BufferView) -> Result<usize> {
    if T::DTYPE != view.dtype {
        return Err(Error::InvalidArg(format!(
            "Mat element dtype {} does not match buffer dtype {}",
            T::DTYPE,
            view.dtype
        )));
    }
    if size_of::<T>() != packet::dtype_size(T::DTYPE) {
        return Err(Error::InvalidArg(
            "MatElement size does not match its dtype".into(),
        ));
    }
    if !layout_is_contiguous(
        &view.shape[..view.ndim as usize],
        &view.strides[..view.ndim as usize],
        view.dtype,
    )? {
        return Err(Error::InvalidArg(
            "typed Mat slices require a contiguous layout".into(),
        ));
    }
    let count = element_count(&view.shape[..view.ndim as usize])?;
    if count > 0 && (view.data.is_null() || !(view.data as usize).is_multiple_of(align_of::<T>())) {
        return Err(Error::InvalidArg(
            "Mat data pointer is null or misaligned for the requested element type".into(),
        ));
    }
    Ok(count)
}

fn typed_slice_from_view<T: MatElement>(view: &BufferView) -> Result<&[T]> {
    let count = validate_typed_slice::<T>(view)?;
    if count == 0 {
        return Ok(&[]);
    }
    // SAFETY: layout validation proves the contiguous range lies in the borrowed buffer, and the
    // MatElement contract plus checks above prove the pointer type and alignment are valid.
    Ok(unsafe { std::slice::from_raw_parts(view.data as *const T, count) })
}

fn typed_mut_slice_from_view<T: MatElement>(view: &mut BufferView) -> Result<&mut [T]> {
    let count = validate_typed_slice::<T>(view)?;
    if count == 0 {
        return Ok(&mut []);
    }
    // SAFETY: the mutable view comes from Packet::make_mutable_buffer, which guarantees unique
    // writable access. The remaining checks are the same as for the immutable slice path.
    Ok(unsafe { std::slice::from_raw_parts_mut(view.data as *mut T, count) })
}

fn element_count(shape: &[i64]) -> Result<usize> {
    let mut count = 1usize;
    for &dim in shape {
        let dim = usize::try_from(dim)
            .map_err(|_| Error::InvalidArg("Mat dimension is too large".into()))?;
        count = count
            .checked_mul(dim)
            .ok_or_else(|| Error::InvalidArg("Mat element count overflow".into()))?;
    }
    Ok(count)
}

fn adjust_roi(view: &mut BufferView, roi: Roi) -> Result<()> {
    if view.ndim != 2 && view.ndim != 3 {
        return Err(Error::InvalidArg(
            "Mat ROI requires a 2D or HWC view".into(),
        ));
    }
    if roi.x < 0 || roi.y < 0 || roi.width < 0 || roi.height < 0 {
        return Err(Error::InvalidArg(
            "Mat ROI coordinates and extents must not be negative".into(),
        ));
    }
    let cols = view.shape[1];
    let rows = view.shape[0];
    let right = roi
        .x
        .checked_add(roi.width)
        .ok_or_else(|| Error::InvalidArg("Mat ROI right edge overflow".into()))?;
    let bottom = roi
        .y
        .checked_add(roi.height)
        .ok_or_else(|| Error::InvalidArg("Mat ROI bottom edge overflow".into()))?;
    if right > cols || bottom > rows {
        return Err(Error::InvalidArg(format!(
            "Mat ROI [{x}, {y}, {width}, {height}] exceeds {cols}x{rows}",
            x = roi.x,
            y = roi.y,
            width = roi.width,
            height = roi.height,
        )));
    }
    let empty = roi.width == 0 || roi.height == 0 || (view.ndim == 3 && view.shape[2] == 0);
    if !empty {
        let offset = roi
            .y
            .checked_mul(view.strides[0])
            .and_then(|value| value.checked_add(roi.x.checked_mul(view.strides[1])?))
            .ok_or_else(|| Error::InvalidArg("Mat ROI offset overflow".into()))?;
        let offset = usize::try_from(offset)
            .map_err(|_| Error::InvalidArg("Mat ROI offset exceeds addressable memory".into()))?;
        if !view.data.is_null() {
            // SAFETY: the non-empty ROI is inside the parent shape and the parent view was
            // validated, so this offset stays within the parent allocation.
            view.data = unsafe { view.data.add(offset) };
        }
    }
    // An empty view has no elements to address. Keep the parent pointer instead of forming a
    // potentially out-of-allocation pointer from ROI coordinates that need not identify storage.
    view.shape[0] = roi.height;
    view.shape[1] = roi.width;
    Ok(())
}

fn copy_view_to_contiguous(view: &BufferView) -> Result<BufferData> {
    let shape = &view.shape[..view.ndim as usize];
    let strides = &view.strides[..view.ndim as usize];
    validate_layout(shape, strides, view.dtype, view.data, None)?;
    let mut output = BufferData::new(shape, view.dtype)?;
    let count = element_count(shape)?;
    if count == 0 {
        return Ok(output);
    }
    let element_size = packet::dtype_size(view.dtype);
    if layout_is_contiguous(shape, strides, view.dtype)? {
        // SAFETY: both ranges were validated to contain count * element_size bytes.
        unsafe {
            ptr::copy_nonoverlapping(
                view.data as *const u8,
                output.bytes.as_mut_ptr(),
                count * element_size,
            )
        };
        return Ok(output);
    }

    let source = view.data as *const u8;
    let destination = output.bytes.as_mut_ptr();
    let mut coordinates = vec![0i64; shape.len()];
    for element in 0..count {
        let offset = coordinates
            .iter()
            .zip(strides)
            .try_fold(0i128, |offset, (&coordinate, &stride)| {
                offset.checked_add(i128::from(coordinate) * i128::from(stride))
            })
            .ok_or_else(|| Error::InvalidArg("Mat copy offset overflow".into()))?;
        let offset = usize::try_from(offset)
            .map_err(|_| Error::InvalidArg("Mat copy offset exceeds addressable memory".into()))?;
        // SAFETY: validation proves this element lies in the source allocation; the destination
        // has exactly count contiguous elements.
        unsafe {
            ptr::copy_nonoverlapping(
                source.add(offset),
                destination.add(element * element_size),
                element_size,
            )
        };
        for axis in (0..shape.len()).rev() {
            coordinates[axis] += 1;
            if coordinates[axis] < shape[axis] {
                break;
            }
            coordinates[axis] = 0;
        }
    }
    Ok(output)
}
