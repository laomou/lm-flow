#ifndef LMFLOW_CPP_KERNELS_IMAGE_GEOMETRY_HPP_
#define LMFLOW_CPP_KERNELS_IMAGE_GEOMETRY_HPP_

#include <cstdint>
#include <string>
#include <vector>

namespace lmflow {
namespace detail {

bool ResizeImage(const uint8_t *source, int source_width, int source_height,
                 int channels, int width, int height,
                 std::vector<uint8_t> *output, std::string *error);
bool CropImage(const uint8_t *source, int source_width, int source_height,
               int channels, int x, int y, int width, int height,
               std::vector<uint8_t> *output, std::string *error);
bool FlipImage(const uint8_t *source, int width, int height, int channels,
               bool horizontal, std::vector<uint8_t> *output,
               std::string *error);

} // namespace detail
} // namespace lmflow

#endif // LMFLOW_CPP_KERNELS_IMAGE_GEOMETRY_HPP_
