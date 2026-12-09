#include "image_io.hpp"

#include <algorithm>
#include <cctype>
#include <limits>
#include <memory>
#include <utility>

#define STB_IMAGE_STATIC
#define STB_IMAGE_WRITE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image.h"
#include "stb_image_write.h"

namespace lmflow {
namespace detail {
namespace {

std::string LowerExtension(const std::string &path) {
  const size_t slash = path.find_last_of("/\\");
  const size_t dot = path.find_last_of('.');
  if (dot == std::string::npos || (slash != std::string::npos && dot < slash))
    return {};
  std::string ext = path.substr(dot);
  std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return ext;
}

std::string LowerFormat(std::string format) {
  std::transform(
      format.begin(), format.end(), format.begin(),
      [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  if (format == "jpeg")
    return "jpg";
  return format;
}

void SwapRedBlue(uint8_t *pixels, size_t pixel_count, int channels) {
  if (channels < 3)
    return;
  for (size_t i = 0; i < pixel_count; ++i) {
    std::swap(pixels[i * channels], pixels[i * channels + 2]);
  }
}

void StbWriteCallback(void *context, void *data, int size) {
  if (size <= 0)
    return;
  auto *output = static_cast<std::vector<uint8_t> *>(context);
  const auto *bytes = static_cast<const uint8_t *>(data);
  output->insert(output->end(), bytes, bytes + size);
}

bool BuildDecodedImage(uint8_t *data, int width, int height, int channels,
                       ColorOrder order, DecodedImage *image,
                       std::string *error) {
  std::unique_ptr<uint8_t, decltype(&stbi_image_free)> owner(data,
                                                             &stbi_image_free);
  if (!owner) {
    if (error)
      *error = "failed to decode image: " + std::string(stbi_failure_reason());
    return false;
  }
  if (width <= 0 || height <= 0 || channels < 1 || channels > 4) {
    if (error)
      *error = "decoded image has unsupported dimensions or channel count";
    return false;
  }
  const size_t w = static_cast<size_t>(width);
  const size_t h = static_cast<size_t>(height);
  if (h > std::numeric_limits<size_t>::max() / w) {
    if (error)
      *error = "decoded image dimensions overflow storage size";
    return false;
  }
  const size_t pixel_count = w * h;
  if (pixel_count >
      std::numeric_limits<size_t>::max() / static_cast<size_t>(channels)) {
    if (error)
      *error = "decoded image dimensions overflow storage size";
    return false;
  }
  std::vector<uint8_t> pixels(owner.get(),
                              owner.get() + pixel_count * channels);
  if (order == ColorOrder::kBgr)
    SwapRedBlue(pixels.data(), pixel_count, channels);
  image->width = width;
  image->height = height;
  image->channels = channels;
  image->pixels = std::move(pixels);
  return true;
}

} // namespace

bool ParseColorOrder(const std::string &value, ColorOrder *order,
                     std::string *error) {
  if (value == "rgb") {
    *order = ColorOrder::kRgb;
    return true;
  }
  if (value == "bgr") {
    *order = ColorOrder::kBgr;
    return true;
  }
  if (error)
    *error = "color_order must be 'rgb' or 'bgr'";
  return false;
}

bool HasSupportedImageExtension(const std::string &path) {
  const std::string ext = LowerExtension(path);
  return ext == ".png" || ext == ".jpg" || ext == ".jpeg";
}

bool IsSupportedImageFormat(const std::string &format, std::string *error) {
  const std::string normalized = LowerFormat(format);
  if (normalized == "png" || normalized == "jpg")
    return true;
  if (error)
    *error = "format must be 'png', 'jpg', or 'jpeg'";
  return false;
}

bool ReadImage(const std::string &path, ColorOrder order, DecodedImage *image,
               std::string *error) {
  int width = 0, height = 0, channels = 0;
  uint8_t *data = stbi_load(path.c_str(), &width, &height, &channels, 0);
  return BuildDecodedImage(data, width, height, channels, order, image, error);
}

bool WriteImage(const std::string &path, const uint8_t *pixels, int width,
                int height, int channels, ColorOrder order, int quality,
                std::string *error) {
  if (!pixels || width <= 0 || height <= 0 || channels < 1 || channels > 4) {
    if (error)
      *error = "invalid image data for writing";
    return false;
  }
  if (width > std::numeric_limits<int>::max() / channels) {
    if (error)
      *error = "image row stride overflows int";
    return false;
  }
  const size_t w = static_cast<size_t>(width);
  const size_t h = static_cast<size_t>(height);
  if (h > std::numeric_limits<size_t>::max() / w) {
    if (error)
      *error = "image dimensions overflow storage size";
    return false;
  }
  const size_t pixel_count = w * h;
  if (pixel_count >
      std::numeric_limits<size_t>::max() / static_cast<size_t>(channels)) {
    if (error)
      *error = "image dimensions overflow storage size";
    return false;
  }
  const std::string ext = LowerExtension(path);
  std::vector<uint8_t> reordered;
  if (order == ColorOrder::kBgr && channels >= 3) {
    const size_t byte_count = pixel_count * static_cast<size_t>(channels);
    reordered.assign(pixels, pixels + byte_count);
    SwapRedBlue(reordered.data(), pixel_count, channels);
    pixels = reordered.data();
  }

  int ok = 0;
  if (ext == ".png") {
    ok = stbi_write_png(path.c_str(), width, height, channels, pixels,
                        width * channels);
  } else if (ext == ".jpg" || ext == ".jpeg") {
    if (channels != 1 && channels != 3) {
      if (error)
        *error = "JPEG writing requires grayscale or three-channel image data";
      return false;
    }
    ok = stbi_write_jpg(path.c_str(), width, height, channels, pixels, quality);
  } else {
    if (error)
      *error = "unsupported image extension (expected .png, .jpg, or .jpeg)";
    return false;
  }
  if (!ok) {
    if (error)
      *error = "failed to write image: " + path;
    return false;
  }
  return true;
}

bool EncodeImage(const uint8_t *pixels, int width, int height, int channels,
                 ColorOrder order, int quality, const std::string &format,
                 std::vector<uint8_t> *encoded, std::string *error) {
  if (!pixels || width <= 0 || height <= 0 || channels < 1 || channels > 4) {
    if (error)
      *error = "invalid image data for encoding";
    return false;
  }
  if (width > std::numeric_limits<int>::max() / channels) {
    if (error)
      *error = "image row stride overflows int";
    return false;
  }
  const std::string normalized = LowerFormat(format);
  if (normalized != "png" && normalized != "jpg") {
    if (error)
      *error = "format must be 'png', 'jpg', or 'jpeg'";
    return false;
  }
  if (normalized == "jpg" && channels != 1 && channels != 3) {
    if (error)
      *error = "JPEG encoding requires grayscale or three-channel image data";
    return false;
  }
  const size_t w = static_cast<size_t>(width);
  const size_t h = static_cast<size_t>(height);
  if (h > std::numeric_limits<size_t>::max() / w) {
    if (error)
      *error = "image dimensions overflow storage size";
    return false;
  }
  const size_t pixel_count = w * h;
  if (pixel_count >
      std::numeric_limits<size_t>::max() / static_cast<size_t>(channels)) {
    if (error)
      *error = "image dimensions overflow storage size";
    return false;
  }
  std::vector<uint8_t> reordered;
  if (order == ColorOrder::kBgr && channels >= 3) {
    const size_t byte_count = pixel_count * static_cast<size_t>(channels);
    reordered.assign(pixels, pixels + byte_count);
    SwapRedBlue(reordered.data(), pixel_count, channels);
    pixels = reordered.data();
  }

  encoded->clear();
  int ok = 0;
  if (normalized == "png") {
    ok = stbi_write_png_to_func(StbWriteCallback, encoded, width, height,
                                channels, pixels, width * channels);
  } else {
    ok = stbi_write_jpg_to_func(StbWriteCallback, encoded, width, height,
                                channels, pixels, quality);
  }
  if (!ok) {
    if (error)
      *error = "failed to encode image";
    return false;
  }
  return true;
}

bool DecodeImage(const uint8_t *bytes, size_t byte_count, ColorOrder order,
                 DecodedImage *image, std::string *error) {
  if (!bytes || byte_count == 0 ||
      byte_count > static_cast<size_t>(std::numeric_limits<int>::max())) {
    if (error)
      *error = "encoded image byte stream is empty or too large";
    return false;
  }
  int width = 0, height = 0, channels = 0;
  uint8_t *data = stbi_load_from_memory(bytes, static_cast<int>(byte_count),
                                        &width, &height, &channels, 0);
  return BuildDecodedImage(data, width, height, channels, order, image, error);
}

} // namespace detail
} // namespace lmflow
