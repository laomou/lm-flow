#ifndef LMFLOW_CPP_KERNELS_IMAGE_IO_HPP_
#define LMFLOW_CPP_KERNELS_IMAGE_IO_HPP_

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace lmflow {
namespace detail {

enum class ColorOrder { kRgb, kBgr };

struct DecodedImage {
  int width = 0;
  int height = 0;
  int channels = 0;
  std::vector<uint8_t> pixels;
};

bool ParseColorOrder(const std::string &value, ColorOrder *order,
                     std::string *error);
bool HasSupportedImageExtension(const std::string &path);
bool IsSupportedImageFormat(const std::string &format, std::string *error);
bool ReadImage(const std::string &path, ColorOrder order, DecodedImage *image,
               std::string *error);
bool WriteImage(const std::string &path, const uint8_t *pixels, int width,
                int height, int channels, ColorOrder order, int quality,
                std::string *error);
bool EncodeImage(const uint8_t *pixels, int width, int height, int channels,
                 ColorOrder order, int quality, const std::string &format,
                 std::vector<uint8_t> *encoded, std::string *error);
bool DecodeImage(const uint8_t *bytes, size_t byte_count, ColorOrder order,
                 DecodedImage *image, std::string *error);

} // namespace detail
} // namespace lmflow

#endif // LMFLOW_CPP_KERNELS_IMAGE_IO_HPP_
