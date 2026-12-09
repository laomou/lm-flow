#include "image_buffer.hpp"

#include <limits>
#include <utility>

namespace lmflow {
namespace detail {
namespace {

bool CheckedMul(int64_t a, int64_t b, int64_t *out) {
  if (a < 0 || b < 0)
    return false;
  if (a != 0 && b > std::numeric_limits<int64_t>::max() / a)
    return false;
  *out = a * b;
  return true;
}

bool CheckedAdd(int64_t a, int64_t b, int64_t *out) {
  if (a < 0 || b < 0 || a > std::numeric_limits<int64_t>::max() - b)
    return false;
  *out = a + b;
  return true;
}

} // namespace

bool ValidateImageBuffer(const LMFlowBuffer &buffer, ImageShape *shape,
                         std::string *error) {
  if (buffer.device != LMFLOW_DEVICE_CPU) {
    if (error)
      *error = "only CPU images are supported";
    return false;
  }
  if (buffer.dtype != LMFLOW_DTYPE_U8) {
    if (error)
      *error = "only U8 images are supported";
    return false;
  }
  if (buffer.ndim != 2 && buffer.ndim != 3) {
    if (error)
      *error = "only 2D grayscale or 3D HWC images are supported";
    return false;
  }
  if (!buffer.data) {
    if (error)
      *error = "image buffer data must not be null";
    return false;
  }
  const int64_t height = buffer.shape[0];
  const int64_t width = buffer.shape[1];
  const int64_t channels = buffer.ndim == 2 ? 1 : buffer.shape[2];
  if (height <= 0 || width <= 0 || channels < 1 || channels > 4 ||
      height > std::numeric_limits<int>::max() ||
      width > std::numeric_limits<int>::max()) {
    if (error)
      *error = "image dimensions or channel count are invalid";
    return false;
  }
  const int64_t row_stride = buffer.strides[0];
  const int64_t col_stride = buffer.strides[1];
  const int64_t channel_stride = buffer.ndim == 2 ? 1 : buffer.strides[2];
  if (row_stride <= 0 || col_stride <= 0 || channel_stride <= 0) {
    if (error)
      *error = "image strides must be positive";
    return false;
  }

  int64_t row_extent = 0;
  int64_t col_extent = 0;
  int64_t row_col_extent = 0;
  int64_t channel_extent = 0;
  int64_t extent = 0;
  if (!CheckedMul(height - 1, row_stride, &row_extent) ||
      !CheckedMul(width - 1, col_stride, &col_extent) ||
      !CheckedAdd(row_extent, col_extent, &row_col_extent) ||
      !CheckedMul(channels - 1, channel_stride, &channel_extent) ||
      !CheckedAdd(row_col_extent, channel_extent, &extent)) {
    if (error)
      *error = "image stride layout overflows address calculation";
    return false;
  }
  const uintptr_t base = reinterpret_cast<uintptr_t>(buffer.data);
  if (base >
      std::numeric_limits<uintptr_t>::max() - static_cast<uintptr_t>(extent)) {
    if (error)
      *error = "image stride layout overflows address range";
    return false;
  }
  if (shape) {
    shape->width = static_cast<int>(width);
    shape->height = static_cast<int>(height);
    shape->channels = static_cast<int>(channels);
  }
  return true;
}

bool PackImageBuffer(const LMFlowBuffer &buffer, const ImageShape &shape,
                     std::vector<uint8_t> *pixels, std::string *error) {
  const size_t w = static_cast<size_t>(shape.width);
  const size_t h = static_cast<size_t>(shape.height);
  const size_t c = static_cast<size_t>(shape.channels);
  if (h > std::numeric_limits<size_t>::max() / w) {
    if (error)
      *error = "image dimensions overflow storage size";
    return false;
  }
  const size_t pixel_count = w * h;
  if (pixel_count > std::numeric_limits<size_t>::max() / c) {
    if (error)
      *error = "image dimensions overflow storage size";
    return false;
  }
  const int64_t row_stride = buffer.strides[0];
  const int64_t col_stride = buffer.strides[1];
  const int64_t channel_stride = buffer.ndim == 2 ? 1 : buffer.strides[2];
  pixels->resize(pixel_count * c);
  const auto *source = static_cast<const uint8_t *>(buffer.data);
  size_t out = 0;
  for (int y = 0; y < shape.height; ++y) {
    for (int x = 0; x < shape.width; ++x) {
      for (int channel = 0; channel < shape.channels; ++channel) {
        const int64_t offset = static_cast<int64_t>(y) * row_stride +
                               static_cast<int64_t>(x) * col_stride +
                               static_cast<int64_t>(channel) * channel_stride;
        (*pixels)[out++] = source[offset];
      }
    }
  }
  return true;
}

bool ReadImageBuffer(const LMFlowBuffer &buffer, ImageShape *shape,
                     std::vector<uint8_t> *pixels, std::string *error) {
  ImageShape parsed;
  if (!ValidateImageBuffer(buffer, &parsed, error))
    return false;
  if (!PackImageBuffer(buffer, parsed, pixels, error))
    return false;
  if (shape)
    *shape = parsed;
  return true;
}

lmflow::Packet NewImagePacket(const ImageShape &shape, LMFlowBuffer *buffer) {
  const int64_t dimensions[3]{shape.height, shape.width, shape.channels};
  return lmflow::Packet::NewBuffer(shape.channels == 1 ? 2 : 3, dimensions,
                                   LMFLOW_DTYPE_U8, buffer);
}

} // namespace detail
} // namespace lmflow
