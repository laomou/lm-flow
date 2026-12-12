//! Rust-native Mat behavior through its public API and the existing BUFFER Graph path.

use std::sync::Once;

use lmflow::mat::{Mat, Roi};
use lmflow::metadata::MetadataValue;
use lmflow::packet::{type_id, BufferData, Builtin};
use lmflow::{register_kernel, Graph, Kernel, KernelContract, KernelCtx, Packet, Timestamp};

#[test]
fn zeros_and_typed_roundtrip_use_buffer_dtype() {
    let mut mat = Mat::zeros(&[2, 3], lmflow::packet::dtype::F32).unwrap();
    assert_eq!(mat.shape(), &[2, 3]);
    assert_eq!(mat.strides(), &[12, 4]);
    assert_eq!(mat.ndim(), 2);
    assert_eq!(mat.dtype(), lmflow::packet::dtype::F32);
    assert_eq!(mat.rows(), 2);
    assert_eq!(mat.cols(), 3);
    assert_eq!(mat.channels(), 1);
    assert!(mat.is_contiguous());
    assert!(mat
        .as_slice::<f32>()
        .unwrap()
        .iter()
        .all(|value| *value == 0.0));

    mat.as_mut_slice::<f32>()
        .unwrap()
        .copy_from_slice(&[1.0, 2.0, 3.0, 4.0, 5.0, 6.0]);
    assert_eq!(
        mat.as_slice::<f32>().unwrap(),
        &[1.0, 2.0, 3.0, 4.0, 5.0, 6.0]
    );
    assert!(mat.as_slice::<i32>().is_err());

    let packet = mat.to_packet();
    assert_eq!(packet.type_id(), type_id::BUFFER);
    let restored = Mat::from_packet(&packet).unwrap();
    assert_eq!(
        restored.as_slice::<f32>().unwrap(),
        mat.as_slice::<f32>().unwrap()
    );
    assert_eq!(restored.to_packet().type_id(), type_id::BUFFER);
}

#[test]
fn clone_shares_until_mutation_then_cow_isolates() {
    let original = Mat::from_vec(
        &[2, 2],
        lmflow::packet::dtype::I32,
        vec![1, 0, 0, 0, 2, 0, 0, 0, 3, 0, 0, 0, 4, 0, 0, 0],
    )
    .unwrap();
    let mut cloned = original.clone();

    let original_packet = original.to_packet();
    let cloned_packet = cloned.to_packet();
    assert_eq!(original_packet.ref_count(), 4);
    assert_eq!(cloned_packet.ref_count(), 4);
    assert_eq!(
        original.as_slice::<i32>().unwrap().as_ptr(),
        cloned.as_slice::<i32>().unwrap().as_ptr()
    );
    drop(original_packet);
    drop(cloned_packet);

    cloned.as_mut_slice::<i32>().unwrap()[0] = 99;
    assert_eq!(original.as_slice::<i32>().unwrap(), &[1, 2, 3, 4]);
    assert_eq!(cloned.as_slice::<i32>().unwrap(), &[99, 2, 3, 4]);
    assert_ne!(
        original.as_slice::<i32>().unwrap().as_ptr(),
        cloned.as_slice::<i32>().unwrap().as_ptr()
    );
}

#[test]
fn roi_preserves_parent_strides_and_checks_bounds() {
    let mut mat = Mat::from_vec(&[3, 4], lmflow::packet::dtype::U8, (0u8..12).collect()).unwrap();
    let roi = mat
        .roi(Roi {
            x: 1,
            y: 1,
            width: 2,
            height: 2,
        })
        .unwrap();
    assert_eq!(roi.shape(), &[2, 2]);
    assert_eq!(roi.strides(), &[4, 1]);
    assert!(!roi.is_contiguous());
    assert!(roi.as_slice::<u8>().is_err());

    let row0 = unsafe { std::slice::from_raw_parts(roi.data() as *const u8, 2) };
    let row1 = unsafe {
        std::slice::from_raw_parts((roi.data() as *const u8).add(roi.strides()[0] as usize), 2)
    };
    assert_eq!(row0, &[5, 6]);
    assert_eq!(row1, &[9, 10]);

    assert!(mat
        .roi(Roi {
            x: 3,
            y: 0,
            width: 2,
            height: 1
        })
        .is_err());
    assert!(mat
        .roi(Roi {
            x: -1,
            y: 0,
            width: 1,
            height: 1
        })
        .is_err());
    assert!(mat
        .roi(Roi {
            x: 0,
            y: 0,
            width: 0,
            height: 0
        })
        .is_ok());

    mat.roi_mut(Roi {
        x: 1,
        y: 1,
        width: 1,
        height: 1,
    })
    .unwrap()
    .as_mut_slice::<u8>()
    .unwrap()[0] = 77;
    assert_eq!(mat.as_slice::<u8>().unwrap()[5], 77);
}

#[test]
fn empty_roi_does_not_form_out_of_allocation_pointers() {
    let mut buffer = BufferData::new(&[2, 2], lmflow::packet::dtype::U8).unwrap();
    buffer.bytes = lmflow::AlignedBytes::new(6).unwrap();
    buffer.strides[0] = 4;
    let mut mat = Mat::from_buffer(buffer).unwrap();
    let base = mat.view().unwrap().data();
    let roi = Roi {
        x: 2,
        y: 2,
        width: 0,
        height: 0,
    };

    let empty = mat.roi(roi).unwrap();
    assert_eq!(empty.shape(), &[0, 0]);
    assert_eq!(empty.data(), base);

    let empty = mat.roi_mut(roi).unwrap();
    assert_eq!(empty.shape(), &[0, 0]);
    assert_eq!(empty.data(), base as *mut _);
}

#[test]
fn hwc_roi_keeps_channel_axis_and_strides() {
    let mat = Mat::from_vec(&[2, 3, 2], lmflow::packet::dtype::U8, (0u8..12).collect()).unwrap();
    let roi = mat
        .roi(Roi {
            x: 1,
            y: 0,
            width: 2,
            height: 2,
        })
        .unwrap();
    assert_eq!(roi.shape(), &[2, 2, 2]);
    assert_eq!(roi.strides(), &[6, 2, 1]);
    assert_eq!(roi.channels(), 2);

    let read = |row: usize, col: usize, channel: usize| unsafe {
        *(roi.data() as *const u8).add(
            row * roi.strides()[0] as usize
                + col * roi.strides()[1] as usize
                + channel * roi.strides()[2] as usize,
        )
    };
    assert_eq!(
        [read(0, 0, 0), read(0, 1, 1), read(1, 0, 0), read(1, 1, 1)],
        [2, 5, 8, 11]
    );
}

#[test]
fn packet_conversion_preserves_timestamp_and_metadata() {
    let mat = Mat::from_vec(&[1, 2], lmflow::packet::dtype::U16, vec![7, 0, 9, 0]).unwrap();
    let packet = mat
        .into_packet()
        .at(Timestamp(42))
        .with_metadata("frame_id", 7i64);
    let restored = Mat::from_packet(&packet).unwrap();
    let restored_packet = restored.to_packet();
    assert_eq!(restored_packet.timestamp(), Timestamp(42));
    assert_eq!(
        restored_packet.metadata_value("frame_id"),
        Some(&MetadataValue::I64(7))
    );
    assert_eq!(restored.as_slice::<u16>().unwrap(), &[7, 9]);
}

#[test]
fn strided_buffer_conversion_materializes_a_contiguous_copy() {
    let mut buffer = BufferData::new(&[2, 3], lmflow::packet::dtype::U8).unwrap();
    buffer.shape[1] = 2;
    buffer.strides[0] = 3;
    buffer.bytes.copy_from_slice(&[1, 2, 0, 3, 4, 0]);
    let mat = Mat::from_buffer(buffer).unwrap();
    assert!(!mat.is_contiguous());

    let packed = mat.to_buffer().unwrap();
    assert_eq!(&packed.shape[..2], &[2, 2]);
    assert_eq!(&packed.strides[..2], &[2, 1]);
    assert_eq!(&packed.bytes[..], &[1, 2, 3, 4]);
}

#[test]
fn invalid_shapes_dtypes_lengths_and_packets_are_rejected() {
    assert!(Mat::zeros(&[2], lmflow::packet::dtype::U8).is_err());
    assert!(Mat::zeros(&[2, 3], 99).is_err());
    assert!(Mat::zeros(&[i64::MAX, 2], lmflow::packet::dtype::U8).is_err());
    assert!(Mat::zeros(&[0, i64::MAX], lmflow::packet::dtype::F64).is_err());
    assert!(Mat::from_vec(&[2, 2], lmflow::packet::dtype::U8, vec![0; 3]).is_err());
    assert!(Mat::from_packet(&Packet::from_i64(1)).is_err());

    let mut invalid_strides = BufferData::new(&[2, 2], lmflow::packet::dtype::U8).unwrap();
    invalid_strides.strides[0] = 100;
    assert!(Mat::from_buffer(invalid_strides).is_err());

    let mut invalid_ndim = BufferData::new(&[2, 2], lmflow::packet::dtype::U8).unwrap();
    invalid_ndim.ndim = 1;
    assert!(Mat::from_buffer(invalid_ndim).is_err());
}

#[test]
fn malformed_buffer_ndim_is_rejected_without_panicking() {
    for ndim in [-1, (lmflow::packet::MAX_DIMS + 1) as i32, i32::MAX] {
        let mut buffer = BufferData::new(&[2, 2], lmflow::packet::dtype::U8).unwrap();
        buffer.ndim = ndim;
        assert!(Mat::from_buffer(buffer).is_err());

        let mut buffer = BufferData::new(&[2, 2], lmflow::packet::dtype::U8).unwrap();
        buffer.ndim = ndim;
        let packet = Packet::from_builtin(Builtin::Buffer(buffer));
        assert!(Mat::from_packet(&packet).is_err());
    }
}

#[test]
fn empty_matrix_is_contiguous_and_has_an_empty_slice() {
    let mat = Mat::zeros(&[0, 3], lmflow::packet::dtype::U8).unwrap();
    assert!(mat.is_contiguous());
    assert!(mat.as_slice::<u8>().unwrap().is_empty());
}

#[derive(Default)]
struct BufferIdentity;

impl Kernel for BufferIdentity {
    fn get_contract(contract: &mut KernelContract) {
        contract.input_type(0, type_id::BUFFER);
        contract.output_type(0, type_id::BUFFER);
    }

    fn process(&mut self, context: &mut KernelCtx) -> lmflow::Result<()> {
        context.forward(0, 0)
    }
}

fn register_buffer_identity() {
    static ONCE: Once = Once::new();
    ONCE.call_once(|| register_kernel::<BufferIdentity>("MatBufferIdentity").unwrap());
}

#[test]
fn graph_buffer_path_keeps_mat_as_an_ordinary_buffer_packet() {
    register_buffer_identity();
    let graph = Graph::from_yaml(
        r#"
nodes:
  - { name: identity, kernel: MatBufferIdentity, input_ports: [in], output_ports: [out] }
input_ports: [in]
output_ports: [out]
"#,
    )
    .unwrap();
    let output = graph.add_poller("out").unwrap();
    graph.start().unwrap();
    let mat = Mat::from_vec(
        &[1, 3],
        lmflow::packet::dtype::I32,
        vec![10, 0, 0, 0, 20, 0, 0, 0, 30, 0, 0, 0],
    )
    .unwrap();
    graph
        .input("in")
        .unwrap()
        .send(mat.into_packet().at(Timestamp(17)))
        .unwrap();
    graph.close_all_inputs();
    graph.wait_done().unwrap();

    let packet = output.next().unwrap();
    assert_eq!(packet.type_id(), type_id::BUFFER);
    assert_eq!(packet.timestamp(), Timestamp(17));
    let mat = Mat::from_packet(&packet).unwrap();
    assert_eq!(mat.as_slice::<i32>().unwrap(), &[10, 20, 30]);
    assert!(output.next().is_none());
}
