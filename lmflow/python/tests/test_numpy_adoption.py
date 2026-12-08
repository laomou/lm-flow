import unittest

import numpy as np
import lmflow


class TestNumpyAdoption(unittest.TestCase):
    def test_repeated_adoption_restores_writability_after_last_release(self):
        import gc

        for first_to_release in (0, 1):
            with self.subTest(first_to_release=first_to_release):
                source = np.arange(8, dtype=np.float32)
                packets = [lmflow.Packet.from_numpy(source), lmflow.Packet.from_numpy(source)]
                self.assertFalse(source.flags.writeable)
                packets[first_to_release] = None
                gc.collect()
                self.assertFalse(source.flags.writeable)
                with self.assertRaises(ValueError):
                    source[0] = -1
                packets[1 - first_to_release] = None
                gc.collect()
                self.assertTrue(source.flags.writeable)
                # The final release must remove the previous adoption state.
                packet = lmflow.Packet.from_numpy(source)
                self.assertFalse(source.flags.writeable)
                del packet
                self.assertTrue(source.flags.writeable)

    def test_repeated_adoption_preserves_original_readonly_flag(self):
        source = np.arange(8, dtype=np.float32)
        source.setflags(write=False)
        first = lmflow.Packet.from_numpy(source)
        second = lmflow.Packet.from_numpy(source)
        del first, second
        self.assertFalse(source.flags.writeable)


    def test_misaligned_base_view_is_copied_to_aligned_buffer(self):
        storage = np.empty(17, dtype=np.uint8)
        source = storage[1:].view(np.float64)
        source[:] = [1.5, 2.5]

        packet = lmflow.Packet.from_numpy(source)
        self.assertTrue(source.flags.writeable)
        view = packet.as_numpy()
        self.assertEqual(view.ctypes.data % source.dtype.alignment, 0)
        self.assertFalse(np.shares_memory(view, source))
        np.testing.assert_array_equal(view, [1.5, 2.5])

        source[0] = -7.0
        np.testing.assert_array_equal(view, [1.5, 2.5])
        writable = packet.make_mutable()
        self.assertEqual(writable.ctypes.data % source.dtype.alignment, 0)
        writable[1] = 9.0
        np.testing.assert_array_equal(writable, [1.5, 9.0])
        np.testing.assert_array_equal(view, [1.5, 2.5])

    def test_misaligned_active_stride_is_copied_to_aligned_buffer(self):
        storage = np.empty(32, dtype=np.uint8)
        source = np.ndarray((2,), dtype=np.float64, buffer=storage, strides=(9,))
        source[:] = [3.5, 4.5]

        packet = lmflow.Packet.from_numpy(source)
        self.assertTrue(source.flags.writeable)
        view = packet.as_numpy()
        self.assertEqual(view.ctypes.data % source.dtype.alignment, 0)
        self.assertFalse(np.shares_memory(view, source))
        np.testing.assert_array_equal(view, [3.5, 4.5])
