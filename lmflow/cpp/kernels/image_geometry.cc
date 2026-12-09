#include "image_geometry.hpp"

#include <algorithm>
#include <cstring>
#include <limits>

namespace lmflow {
namespace detail {
namespace {

bool ValidateImage(const uint8_t *source, int width, int height, int channels,
                   std::string *error) {
  if (!source || width <= 0 || height <= 0 || channels < 1 || channels > 4) {
    if (error)
      *error = "invalid image data";
    return false;
  }
  const size_t w = static_cast<size_t>(width);
  const size_t h = static_cast<size_t>(height);
  const size_t c = static_cast<size_t>(channels);
  if (h > std::numeric_limits<size_t>::max() / w ||
      w * h > std::numeric_limits<size_t>::max() / c) {
    if (error)
      *error = "image dimensions overflow storage size";
    return false;
  }
  return true;
}

} // namespace

bool ResizeImage(const uint8_t *source, int source_width, int source_height,
                 int channels, int width, int height,
                 std::vector<uint8_t> *output, std::string *error) {
  if (!ValidateImage(source, source_width, source_height, channels, error))
    return false;
  if (width <= 0 || height <= 0) {
    if (error)
      *error = "resize width and height must be positive";
    return false;
  }
  if (static_cast<size_t>(width) >
          std::numeric_limits<size_t>::max() / static_cast<size_t>(height) ||
      static_cast<size_t>(width) * static_cast<size_t>(height) >
          std::numeric_limits<size_t>::max() / static_cast<size_t>(channels)) {
    if (error)
      *error = "resized dimensions overflow storage size";
    return false;
  }
  const size_t dst_size = static_cast<size_t>(width) *
                          static_cast<size_t>(height) *
                          static_cast<size_t>(channels);
  output->resize(dst_size);
  const size_t row_bytes =
      static_cast<size_t>(width) * static_cast<size_t>(channels);
  for (int y = 0; y < height; ++y) {
    const int source_y =
        static_cast<int>(static_cast<int64_t>(y) * source_height / height);
    for (int x = 0; x < width; ++x) {
      const int source_x =
          static_cast<int>(static_cast<int64_t>(x) * source_width / width);
      const size_t source_offset =
          (static_cast<size_t>(source_y) * static_cast<size_t>(source_width) +
           static_cast<size_t>(source_x)) *
          static_cast<size_t>(channels);
      const size_t destination_offset = static_cast<size_t>(y) * row_bytes +
                                        static_cast<size_t>(x) * channels;
      std::memcpy(output->data() + destination_offset, source + source_offset,
                  channels);
    }
  }
  return true;
}

bool CropImage(const uint8_t *source, int source_width, int source_height,
               int channels, int x, int y, int width, int height,
               std::vector<uint8_t> *output, std::string *error) {
  if (!ValidateImage(source, source_width, source_height, channels, error))
    return false;
  if (x < 0 || y < 0 || width <= 0 || height <= 0 || x >= source_width ||
      y >= source_height || width > source_width - x ||
      height > source_height - y) {
    if (error)
      *error = "crop rectangle is outside the source image";
    return false;
  }
  const size_t row_bytes =
      static_cast<size_t>(width) * static_cast<size_t>(channels);
  const size_t byte_count = row_bytes * static_cast<size_t>(height);
  output->resize(byte_count);
  for (int row = 0; row < height; ++row) {
    const size_t source_offset =
        (static_cast<size_t>(y + row) * static_cast<size_t>(source_width) +
         static_cast<size_t>(x)) *
        static_cast<size_t>(channels);
    std::memcpy(output->data() + static_cast<size_t>(row) * row_bytes,
                source + source_offset, row_bytes);
  }
  return true;
}

bool FlipImage(const uint8_t *source, int width, int height, int channels,
               bool horizontal, std::vector<uint8_t> *output,
               std::string *error) {
  if (!ValidateImage(source, width, height, channels, error))
    return false;
  output->resize(static_cast<size_t>(width) * static_cast<size_t>(height) *
                 channels);
  const size_t row_bytes =
      static_cast<size_t>(width) * static_cast<size_t>(channels);
  for (int y = 0; y < height; ++y) {
    const int source_y = horizontal ? y : height - 1 - y;
    if (!horizontal) {
      std::memcpy(output->data() + static_cast<size_t>(y) * row_bytes,
                  source + static_cast<size_t>(source_y) * row_bytes,
                  row_bytes);
      continue;
    }
    for (int x = 0; x < width; ++x) {
      const size_t source_offset =
          (static_cast<size_t>(source_y) * static_cast<size_t>(width) +
           static_cast<size_t>(width - 1 - x)) *
          static_cast<size_t>(channels);
      const size_t destination_offset = static_cast<size_t>(y) * row_bytes +
                                        static_cast<size_t>(x) * channels;
      std::memcpy(output->data() + destination_offset, source + source_offset,
                  channels);
    }
  }
  return true;
}

} // namespace detail
} // namespace lmflow
